#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/android/binder.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* Kernel ABI layout assertions (LP64 Binder protocol v8). */
_Static_assert(sizeof(struct binder_handle_cookie) == 12,
               "binder_handle_cookie must be packed 12 bytes");
#ifdef __LP64__
_Static_assert(BC_REQUEST_DEATH_NOTIFICATION == 0x400c630eU,
               "LP64 BC_REQUEST_DEATH_NOTIFICATION ABI mismatch");
_Static_assert(sizeof(binder_uintptr_t) == 8,
               "LP64 binder_uintptr_t must be 8 bytes");
_Static_assert(sizeof(binder_size_t) == 8,
               "LP64 binder_size_t must be 8 bytes");
_Static_assert(sizeof(struct flat_binder_object) == 24,
               "LP64 flat_binder_object must be 24 bytes");
_Static_assert(sizeof(struct binder_fd_object) == 24,
               "LP64 binder_fd_object must be 24 bytes");
#endif

#define DEFAULT_BINDER_DEVICE       "/home/art/runtime/binder/binder"
#define BINDER_MMAP_SIZE            (128U * 1024U)

/* Object node IDs: never allocate 0 to non-ServiceManager objects. */
#define NODE_CONTEXT_MGR            ((binder_uintptr_t)0U)
#define NODE_SENSOR_SERVER          ((binder_uintptr_t)1U)
#define NODE_SENSOR_CONN_BASE       ((binder_uintptr_t)0x10000U)
#define DEATH_COOKIE_BASE           ((binder_uintptr_t)0x20000U)

/* Android API 28 Binder transaction codes. */
#define PING_TRANSACTION            0x5f504e47U
#define INTERFACE_TRANSACTION       0x5f4e5446U
#define GET_SERVICE_TRANSACTION     1U
#define CHECK_SERVICE_TRANSACTION   2U
#define ADD_SERVICE_TRANSACTION     3U
#define LIST_SERVICES_TRANSACTION   4U
#define LIST_BY_PREFIX_TRANSACTION  0x5f534450U

#define DESC_SERVICE_MANAGER        "android.os.IServiceManager"
#define DESC_SENSOR_SERVER          "android.gui.SensorServer"
#define DESC_SENSOR_CONN            "android.gui.SensorEventConnection"

#define SENSOR_MAX_CONNS_PER_PID    32U
#define MAX_SERVICE_NAME_LEN        512U
#define MAX_STRING8_LEN             65536U
#define MAX_REPLY_DATA_BYTES        (64U * 1024U)
#define MAX_REPLY_OFFSETS           2048U
#define MAX_BC_BUF_BYTES            4096U
#define MAX_BR_BUF_BYTES            4096U
#define MAX_CTRL_CLIENTS            16
#define MAX_CTRL_CMD_LEN            256

#define EPOLL_TAG_BINDER            1ULL
#define EPOLL_TAG_CTRL_LISTEN       2ULL
#define EPOLL_TAG_CTRL_CLIENT_BASE  0x100ULL
#define EPOLL_TAG_SENSOR_BASE       0x200ULL
#define MAX_HOST_SENSORS            12U
#define SENSORD_SOCK_PATH           "/run/sensord.sock"

#define STATUS_ERROR                (-1)
#define STATUS_UNKNOWN_TRANSACTION  (-EBADMSG)

/* Java Parcel exception codes (android.os.Parcel). */
#define EX_SECURITY                 (-1)
#define EX_NULL_POINTER             (-4)
#define EX_ILLEGAL_STATE            (-5)

struct service_entry {
    char name[MAX_SERVICE_NAME_LEN];
    uint32_t handle;
    pid_t pid;
    binder_uintptr_t death_cookie;
    bool is_process;
};

struct sensor_conn {
    binder_uintptr_t node_id;
    pid_t pid;
    int receive_fd;
    int send_fd;
    uint32_t enabled_mask;
    int32_t interval_ms[MAX_HOST_SENSORS];
};

struct ctrl_client {
    int fd;
    char buf[MAX_CTRL_CMD_LEN];
    size_t used;
};

struct parcel_in {
    const uint8_t *data;
    size_t size;
    size_t pos;
    const binder_size_t *offsets;
    size_t offsets_count;
};

struct parcel_out {
    uint8_t data[MAX_REPLY_DATA_BYTES];
    size_t size;
    binder_size_t offsets[MAX_REPLY_OFFSETS];
    size_t offsets_count;
};

struct bc_buf {
    uint8_t bytes[MAX_BC_BUF_BYTES];
    size_t used;
    int32_t status_slot;
};

static uid_t g_my_uid;
static pid_t g_my_pid;
static int g_binder_fd = -1;
static void *g_binder_map = MAP_FAILED;
static int g_epoll_fd = -1;
static int g_ctrl_listen_fd = -1;
static char g_ctrl_socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static struct ctrl_client g_ctrl_clients[MAX_CTRL_CLIENTS];

static struct service_entry *g_services = NULL;
static size_t g_service_count = 0;
static size_t g_service_cap = 0;

static struct sensor_conn *g_sensor_conns = NULL;
static size_t g_sensor_conn_count = 0;
static size_t g_sensor_conn_cap = 0;

static binder_uintptr_t g_next_conn_id = NODE_SENSOR_CONN_BASE;
static binder_uintptr_t g_next_death_cookie = DEATH_COOKIE_BASE;
static volatile sig_atomic_t g_should_exit = 0;

/* Shared scratch buffer for building replies (single-threaded looper). */
static struct parcel_out g_reply_parcel;

static void on_termination_signal(int sig) {
    (void)sig;
    g_should_exit = 1;
}

/* -------------------- Parcel Reader -------------------- */

static bool pin_read_i32(struct parcel_in *in, int32_t *out) {
    if (in->pos > in->size || in->size - in->pos < 4U) {
        return false;
    }
    memcpy(out, in->data + in->pos, 4U);
    in->pos += 4U;
    return true;
}

static bool pin_read_i64(struct parcel_in *in, int64_t *out) {
    if (in->pos > in->size || in->size - in->pos < 8U) {
        return false;
    }
    memcpy(out, in->data + in->pos, 8U);
    in->pos += 8U;
    return true;
}

static bool pin_read_string16_utf8(struct parcel_in *in, char *out,
                                   size_t out_cap, bool *is_null) {
    int32_t len = 0;
    if (!pin_read_i32(in, &len)) {
        return false;
    }
    if (len == -1) {
        if (is_null) {
            *is_null = true;
        }
        if (out && out_cap > 0U) {
            out[0] = '\0';
        }
        return true;
    }
    if (len < 0 || (uint32_t)len > 65536U) {
        return false;
    }
    size_t u16_len = (size_t)len;
    size_t raw_bytes = (u16_len + 1U) * 2U;
    size_t padded = (raw_bytes + 3U) & ~3U;
    if (in->pos > in->size || in->size - in->pos < padded) {
        return false;
    }

    const uint8_t *src = in->data + in->pos;
    uint16_t term = 0;
    memcpy(&term, src + u16_len * 2U, 2U);
    if (term != 0U) {
        return false;
    }

    size_t dst_pos = 0;
    for (size_t i = 0; i < u16_len; i++) {
        uint16_t ch = 0;
        memcpy(&ch, src + i * 2U, 2U);
        if (ch == 0U) {
            return false;
        }
        if (ch < 0x80U) {
            if (out) {
                if (dst_pos + 1U >= out_cap) {
                    return false;
                }
                out[dst_pos++] = (char)ch;
            }
        } else if (ch < 0x800U) {
            if (out) {
                if (dst_pos + 2U >= out_cap) {
                    return false;
                }
                out[dst_pos++] = (char)(0xC0U | (ch >> 6));
                out[dst_pos++] = (char)(0x80U | (ch & 0x3FU));
            }
        } else {
            if (out) {
                if (dst_pos + 3U >= out_cap) {
                    return false;
                }
                out[dst_pos++] = (char)(0xE0U | (ch >> 12));
                out[dst_pos++] = (char)(0x80U | ((ch >> 6) & 0x3FU));
                out[dst_pos++] = (char)(0x80U | (ch & 0x3FU));
            }
        }
    }
    if (out && out_cap > 0U) {
        out[dst_pos] = '\0';
    }
    in->pos += padded;
    if (is_null) {
        *is_null = false;
    }
    return true;
}

static bool pin_skip_string8(struct parcel_in *in) {
    int32_t len = 0;
    if (!pin_read_i32(in, &len)) {
        return false;
    }
    if (len == -1) {
        return true;
    }
    if (len < 0 || (uint32_t)len > MAX_STRING8_LEN) {
        return false;
    }
    size_t padded = ((size_t)len + 1U + 3U) & ~3U;
    if (in->pos > in->size || in->size - in->pos < padded) {
        return false;
    }
    in->pos += padded;
    return true;
}

static bool pin_enforce_interface(struct parcel_in *in, const char *expected) {
    int32_t strict_policy = 0;
    if (!pin_read_i32(in, &strict_policy)) {
        return false;
    }
    (void)strict_policy;
    char desc[128];
    bool is_null = true;
    if (!pin_read_string16_utf8(in, desc, sizeof(desc), &is_null)) {
        return false;
    }
    return !is_null && strcmp(desc, expected) == 0;
}

static bool pin_has_offset(const struct parcel_in *in, size_t offset) {
    for (size_t i = 0; i < in->offsets_count; i++) {
        if ((size_t)in->offsets[i] == offset) {
            return true;
        }
    }
    return false;
}

static bool pin_read_binder(struct parcel_in *in,
                            struct flat_binder_object *out,
                            bool *has_offset) {
    if (in->pos > in->size || in->size - in->pos < sizeof(*out)) {
        return false;
    }
    size_t obj_pos = in->pos;
    memcpy(out, in->data + in->pos, sizeof(*out));
    in->pos += sizeof(*out);
    if (has_offset) {
        *has_offset = pin_has_offset(in, obj_pos);
    }
    return true;
}

/* -------------------- Parcel Writer -------------------- */

static void pout_reset(struct parcel_out *out) {
    out->size = 0;
    out->offsets_count = 0;
}

static bool pout_write_bytes(struct parcel_out *out, const void *src,
                             size_t len) {
    if (len > MAX_REPLY_DATA_BYTES - out->size) {
        return false;
    }
    memcpy(out->data + out->size, src, len);
    out->size += len;
    return true;
}

static bool pout_write_i32(struct parcel_out *out, int32_t v) {
    return pout_write_bytes(out, &v, 4U);
}

static bool pout_write_string16_utf8(struct parcel_out *out, const char *s) {
    if (!s) {
        return pout_write_i32(out, -1);
    }
    size_t u16_count = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p < 0x80U) {
            p += 1;
            u16_count += 1;
        } else if ((*p & 0xE0U) == 0xC0U && (p[1] & 0xC0U) == 0x80U) {
            p += 2;
            u16_count += 1;
        } else if ((*p & 0xF0U) == 0xE0U && (p[1] & 0xC0U) == 0x80U &&
                   (p[2] & 0xC0U) == 0x80U) {
            p += 3;
            u16_count += 1;
        } else {
            return false;
        }
    }
    size_t raw_bytes = (u16_count + 1U) * 2U;
    size_t padded = (raw_bytes + 3U) & ~3U;
    if (4U + padded > MAX_REPLY_DATA_BYTES - out->size) {
        return false;
    }
    int32_t len32 = (int32_t)u16_count;
    memcpy(out->data + out->size, &len32, 4U);
    out->size += 4U;

    uint8_t *dst = out->data + out->size;
    memset(dst, 0, padded);
    p = (const unsigned char *)s;
    size_t idx = 0;
    while (*p) {
        uint16_t ch = 0;
        if (*p < 0x80U) {
            ch = *p++;
        } else if ((*p & 0xE0U) == 0xC0U) {
            ch = (uint16_t)(((uint16_t)(p[0] & 0x1FU) << 6) |
                            (uint16_t)(p[1] & 0x3FU));
            p += 2;
        } else {
            ch = (uint16_t)(((uint16_t)(p[0] & 0x0FU) << 12) |
                            ((uint16_t)(p[1] & 0x3FU) << 6) |
                            (uint16_t)(p[2] & 0x3FU));
            p += 3;
        }
        memcpy(dst + idx * 2U, &ch, 2U);
        idx++;
    }
    out->size += padded;
    return true;
}

static bool pout_write_exception(struct parcel_out *out, int32_t code,
                                 const char *msg) {
    return pout_write_i32(out, code) && pout_write_string16_utf8(out, msg);
}

static bool pout_write_null_binder(struct parcel_out *out) {
    struct flat_binder_object obj;
    memset(&obj, 0, sizeof(obj));
    obj.hdr.type = BINDER_TYPE_BINDER;
    obj.flags = 0;
    obj.binder = 0;
    obj.cookie = 0;
    /* Null binder MUST NOT emit an offsets[] entry. */
    return pout_write_bytes(out, &obj, sizeof(obj));
}

static bool pout_write_local_binder(struct parcel_out *out,
                                    binder_uintptr_t node_id) {
    if (node_id == 0U || out->offsets_count >= MAX_REPLY_OFFSETS) {
        return false;
    }
    size_t pos = out->size;
    struct flat_binder_object obj;
    memset(&obj, 0, sizeof(obj));
    obj.hdr.type = BINDER_TYPE_BINDER;
    obj.flags = 0x7fU | FLAT_BINDER_FLAG_ACCEPTS_FDS;
    obj.binder = node_id;
    obj.cookie = node_id;
    if (!pout_write_bytes(out, &obj, sizeof(obj))) {
        return false;
    }
    out->offsets[out->offsets_count++] = (binder_size_t)pos;
    return true;
}

static bool pout_write_handle(struct parcel_out *out, uint32_t handle) {
    if (handle == 0U || out->offsets_count >= MAX_REPLY_OFFSETS) {
        return false;
    }
    size_t pos = out->size;
    struct flat_binder_object obj;
    memset(&obj, 0, sizeof(obj));
    obj.hdr.type = BINDER_TYPE_HANDLE;
    obj.flags = 0x7fU | FLAT_BINDER_FLAG_ACCEPTS_FDS;
    obj.handle = handle;
    obj.cookie = 0;
    if (!pout_write_bytes(out, &obj, sizeof(obj))) {
        return false;
    }
    out->offsets[out->offsets_count++] = (binder_size_t)pos;
    return true;
}

static bool pout_write_fd(struct parcel_out *out, int fd) {
    if (fd < 0 || out->offsets_count >= MAX_REPLY_OFFSETS) {
        return false;
    }
    size_t pos = out->size;
    struct binder_fd_object obj;
    memset(&obj, 0, sizeof(obj));
    obj.hdr.type = BINDER_TYPE_FD;
    obj.pad_flags = 0x7fU | FLAT_BINDER_FLAG_ACCEPTS_FDS;
    obj.fd = (uint32_t)fd;
    obj.cookie = 0;
    if (!pout_write_bytes(out, &obj, sizeof(obj))) {
        return false;
    }
    out->offsets[out->offsets_count++] = (binder_size_t)pos;
    return true;
}

/* -------------------- Binder Write Commands -------------------- */

static void bc_reset(struct bc_buf *bc) {
    bc->used = 0;
    bc->status_slot = 0;
}

static bool bc_append_cmd(struct bc_buf *bc, uint32_t cmd,
                          const void *payload, size_t len) {
    if (4U + len > MAX_BC_BUF_BYTES - bc->used) {
        return false;
    }
    memcpy(bc->bytes + bc->used, &cmd, 4U);
    bc->used += 4U;
    if (len > 0U && payload) {
        memcpy(bc->bytes + bc->used, payload, len);
        bc->used += len;
    }
    return true;
}

static bool bc_flush(struct bc_buf *bc) {
    size_t offset = 0;
    while (offset < bc->used) {
        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.write_size = (binder_size_t)(bc->used - offset);
        bwr.write_buffer = (binder_uintptr_t)(uintptr_t)(bc->bytes + offset);
        int rc = ioctl(g_binder_fd, BINDER_WRITE_READ, &bwr);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "SDBINDER=ioctl_write_failed|errno=%d\n", errno);
            bc->used = 0;
            return false;
        }
        if (bwr.write_consumed == 0) {
            fprintf(stderr, "SDBINDER=ioctl_write_stalled\n");
            bc->used = 0;
            return false;
        }
        offset += (size_t)bwr.write_consumed;
    }
    bc->used = 0;
    return true;
}

static void bc_emit_free_buffer(struct bc_buf *bc, binder_uintptr_t ptr) {
    if (ptr != 0U) {
        (void)bc_append_cmd(bc, BC_FREE_BUFFER, &ptr, sizeof(ptr));
    }
}

static void bc_emit_reply_parcel(struct bc_buf *bc,
                                 const struct parcel_out *reply) {
    struct binder_transaction_data tr;
    memset(&tr, 0, sizeof(tr));
    tr.data_size = (binder_size_t)reply->size;
    tr.offsets_size = (binder_size_t)(reply->offsets_count * sizeof(binder_size_t));
    if (reply->size > 0U) {
        tr.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)reply->data;
    }
    if (reply->offsets_count > 0U) {
        tr.data.ptr.offsets = (binder_uintptr_t)(uintptr_t)reply->offsets;
    }
    (void)bc_append_cmd(bc, BC_REPLY, &tr, sizeof(tr));
}

static void bc_emit_reply_status(struct bc_buf *bc, int32_t status) {
    bc->status_slot = status;
    struct binder_transaction_data tr;
    memset(&tr, 0, sizeof(tr));
    tr.flags = TF_STATUS_CODE;
    tr.data_size = sizeof(bc->status_slot);
    tr.offsets_size = 0;
    tr.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)&bc->status_slot;
    (void)bc_append_cmd(bc, BC_REPLY, &tr, sizeof(tr));
}

/* -------------------- Registry & Sensor State -------------------- */

static bool is_private_name(const char *name) {
    if (!name) {
        return false;
    }
    return strncmp(name, "saidroid.process.", 17U) == 0 ||
           strncmp(name, "saidroid.provider.", 18U) == 0 ||
           strncmp(name, "saidroid.sip.", 13U) == 0;
}

static struct service_entry *find_service(const char *name) {
    for (size_t i = 0; i < g_service_count; i++) {
        if (strcmp(g_services[i].name, name) == 0) {
            return &g_services[i];
        }
    }
    return NULL;
}

static struct service_entry *find_service_by_handle(uint32_t handle) {
    for (size_t i = 0; i < g_service_count; i++) {
        if (g_services[i].handle == handle) {
            return &g_services[i];
        }
    }
    return NULL;
}

static bool pid_has_process_endpoint(pid_t pid) {
    for (size_t i = 0; i < g_service_count; i++) {
        if (g_services[i].is_process && g_services[i].pid == pid) {
            return true;
        }
    }
    return false;
}

static struct service_entry *add_service_slot(void) {
    if (g_service_count == g_service_cap) {
        size_t new_cap = g_service_cap ? g_service_cap * 2U : 64U;
        struct service_entry *next =
            realloc(g_services, new_cap * sizeof(*next));
        if (!next) {
            return NULL;
        }
        g_services = next;
        g_service_cap = new_cap;
    }
    struct service_entry *slot = &g_services[g_service_count++];
    memset(slot, 0, sizeof(*slot));
    return slot;
}

static void sensorfw_sync_active_streams(void);

static void close_sensor_conn_at(size_t idx) {
    if (idx >= g_sensor_conn_count) {
        return;
    }
    uint32_t had_mask = g_sensor_conns[idx].enabled_mask;
    if (g_sensor_conns[idx].receive_fd >= 0) {
        close(g_sensor_conns[idx].receive_fd);
        g_sensor_conns[idx].receive_fd = -1;
    }
    if (g_sensor_conns[idx].send_fd >= 0) {
        close(g_sensor_conns[idx].send_fd);
        g_sensor_conns[idx].send_fd = -1;
    }
    if (idx + 1U < g_sensor_conn_count) {
        g_sensor_conns[idx] = g_sensor_conns[g_sensor_conn_count - 1U];
    }
    g_sensor_conn_count--;
    if (had_mask != 0U) {
        sensorfw_sync_active_streams();
    }
}

static void close_sensor_conns_for_pid(pid_t pid) {
    size_t i = g_sensor_conn_count;
    while (i > 0U) {
        i--;
        if (g_sensor_conns[i].pid == pid) {
            close_sensor_conn_at(i);
        }
    }
}

static size_t count_sensor_conns_for_pid(pid_t pid) {
    size_t count = 0;
    for (size_t i = 0; i < g_sensor_conn_count; i++) {
        if (g_sensor_conns[i].pid == pid) {
            count++;
        }
    }
    return count;
}

static bool find_sensor_conn_index(binder_uintptr_t node_id, size_t *out_idx) {
    for (size_t i = 0; i < g_sensor_conn_count; i++) {
        if (g_sensor_conns[i].node_id == node_id) {
            *out_idx = i;
            return true;
        }
    }
    return false;
}

static struct sensor_conn *create_sensor_conn(pid_t pid) {
    if (count_sensor_conns_for_pid(pid) >= SENSOR_MAX_CONNS_PER_PID) {
        return NULL;
    }
    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC,
                   0, sv) < 0) {
        return NULL;
    }
    if (g_sensor_conn_count == g_sensor_conn_cap) {
        size_t new_cap = g_sensor_conn_cap ? g_sensor_conn_cap * 2U : 32U;
        struct sensor_conn *next =
            realloc(g_sensor_conns, new_cap * sizeof(*next));
        if (!next) {
            close(sv[0]);
            close(sv[1]);
            return NULL;
        }
        g_sensor_conns = next;
        g_sensor_conn_cap = new_cap;
    }
    binder_uintptr_t id = g_next_conn_id++;
    if (id < NODE_SENSOR_CONN_BASE) {
        id = NODE_SENSOR_CONN_BASE;
        g_next_conn_id = id + 1U;
    }
    struct sensor_conn *conn = &g_sensor_conns[g_sensor_conn_count++];
    conn->node_id = id;
    conn->pid = pid;
    conn->receive_fd = sv[0];
    conn->send_fd = sv[1];
    conn->enabled_mask = 0U;
    return conn;
}

/* -------------------- Sailfish sensorfw Live Sensor Bridge -------------------- */

/* Exact API 28 LP64 ASensorEvent layout (104 bytes = 0x68). */
struct sd_asensor_event {
    int32_t version;      /* +0x00: 104 */
    int32_t sensor;       /* +0x04: handle */
    int32_t type;         /* +0x08: Android SENSOR_TYPE_* */
    int32_t reserved0;    /* +0x0c: 0 */
    int64_t timestamp;    /* +0x10: CLOCK_BOOTTIME ns */
    union {
        float data[16];
        struct {
            float x;
            float y;
            float z;
            int8_t status;
            uint8_t reserved[3];
        } vec;
        struct {
            int32_t what;
            int32_t sensor;
        } meta;
        uint64_t u64_val[8];
    } u;                  /* +0x18: 64 bytes */
    uint32_t flags;       /* +0x58: 0 (bit31 requires ack draining) */
    int32_t reserved1[3]; /* +0x5c: 0 */
};

_Static_assert(sizeof(struct sd_asensor_event) == 104,
               "ASensorEvent must be exactly 104 bytes on LP64");

enum sfw_fmt {
    SFW_FMT_ACCEL = 1,    /* 24B: u64 ts_us, f32 x,y,z (mG), i32 pad */
    SFW_FMT_GYRO = 2,     /* 24B: u64 ts_us, f32 x,y,z (mdeg/s), i32 pad */
    SFW_FMT_MAG = 3,      /* 40B: u64 ts_us, i32 x,y,z (nT), i32 rx,ry,rz, i32 lvl, i32 pad */
    SFW_FMT_COMPASS = 4,  /* 24B: u64 ts_us, i32 headings[3], i32 level */
    SFW_FMT_ROT = 9,      /* legacy fallback without compasssensor */
    SFW_FMT_VECTOR = 8,   /* virtual, shares compass and accelerometer */
    SFW_FMT_ALS = 5,      /* 16B: u64 ts_us, u32 lux, u32 pad */
    SFW_FMT_PROX = 6,     /* 16B: u64 ts_us, u32 val, u8 within, u8 pad[3] */
    SFW_FMT_PRESSURE = 7, /* 16B: u64 ts_us, u32 pressure_pa, u32 pad */
    SFW_FMT_GRAVITY = 10, /* virtual, low-pass filtered accelerometer */
};

struct host_sensor {
    int32_t handle;
    int32_t android_type;
    const char *plugin;
    const char *dbus_iface;
    const char *name;
    const char *string_type;
    float max_range;
    float resolution;
    float power_ma;
    int32_t min_delay_us;
    int32_t max_delay_us;
    uint32_t flags;
    enum sfw_fmt fmt;
    size_t rec_size;
    /* Live stream state (active when any sensor_conn enables this slot). */
    int sock_fd;
    int32_t session_id;
    int32_t interval_ms;
    uint8_t rx_buf[512];
    size_t rx_used;
    uint32_t rx_remaining;
    bool rx_in_batch;
};

/* Minimal dynamic libdbus-1 ABI (keeps DT_NEEDED strictly libc.so.6). */
struct sd_dbus_error {
    const char *name;
    const char *message;
    uint64_t pad[6];
};
struct sd_dbus_iter {
    void *pad[16];
};

typedef void (*fn_dbus_error_init)(struct sd_dbus_error *);
typedef void (*fn_dbus_error_free)(struct sd_dbus_error *);
typedef uint32_t (*fn_dbus_error_is_set)(const struct sd_dbus_error *);
typedef void *(*fn_dbus_bus_get)(int, struct sd_dbus_error *);
typedef void *(*fn_dbus_message_new_method_call)(const char *, const char *,
                                                 const char *, const char *);
typedef void (*fn_dbus_message_unref)(void *);
typedef void (*fn_dbus_message_iter_init_append)(void *, struct sd_dbus_iter *);
typedef uint32_t (*fn_dbus_message_iter_append_basic)(struct sd_dbus_iter *, int, const void *);
typedef uint32_t (*fn_dbus_message_iter_init)(void *, struct sd_dbus_iter *);
typedef int (*fn_dbus_message_iter_get_arg_type)(struct sd_dbus_iter *);
typedef uint32_t (*fn_dbus_message_iter_next)(struct sd_dbus_iter *);
typedef void (*fn_dbus_message_iter_recurse)(struct sd_dbus_iter *, struct sd_dbus_iter *);
typedef void (*fn_dbus_message_iter_get_basic)(struct sd_dbus_iter *, void *);
typedef void *(*fn_dbus_connection_send_with_reply_and_block)(void *, void *, int,
                                                              struct sd_dbus_error *);
typedef void (*fn_dbus_connection_unref)(void *);

struct sd_dbus_api {
    bool tried;
    bool ok;
    void *dl;
    void *bus;
    fn_dbus_error_init error_init;
    fn_dbus_error_free error_free;
    fn_dbus_error_is_set error_is_set;
    fn_dbus_bus_get bus_get;
    fn_dbus_message_new_method_call msg_new_call;
    fn_dbus_message_unref msg_unref;
    fn_dbus_message_iter_init_append iter_init_append;
    fn_dbus_message_iter_append_basic iter_append_basic;
    fn_dbus_message_iter_init iter_init;
    fn_dbus_message_iter_get_arg_type iter_get_arg_type;
    fn_dbus_message_iter_next iter_next;
    fn_dbus_message_iter_recurse iter_recurse;
    fn_dbus_message_iter_get_basic iter_get_basic;
    fn_dbus_connection_send_with_reply_and_block send_and_block;
    fn_dbus_connection_unref conn_unref;
};

static struct sd_dbus_api g_dbus;
static struct host_sensor g_host_sensors[MAX_HOST_SENSORS];
static size_t g_host_sensor_count = 0;
static bool g_host_sensors_discovered = false;

static int64_t now_boottime_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static bool sd_dbus_ensure(void) {
    if (g_dbus.tried) {
        return g_dbus.ok;
    }
    g_dbus.tried = true;
    void *dl = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!dl) {
        return false;
    }
    g_dbus.dl = dl;
    g_dbus.error_init = (fn_dbus_error_init)dlsym(dl, "dbus_error_init");
    g_dbus.error_free = (fn_dbus_error_free)dlsym(dl, "dbus_error_free");
    g_dbus.error_is_set = (fn_dbus_error_is_set)dlsym(dl, "dbus_error_is_set");
    g_dbus.bus_get = (fn_dbus_bus_get)dlsym(dl, "dbus_bus_get");
    g_dbus.msg_new_call = (fn_dbus_message_new_method_call)dlsym(dl, "dbus_message_new_method_call");
    g_dbus.msg_unref = (fn_dbus_message_unref)dlsym(dl, "dbus_message_unref");
    g_dbus.iter_init_append = (fn_dbus_message_iter_init_append)dlsym(dl, "dbus_message_iter_init_append");
    g_dbus.iter_append_basic = (fn_dbus_message_iter_append_basic)dlsym(dl, "dbus_message_iter_append_basic");
    g_dbus.iter_init = (fn_dbus_message_iter_init)dlsym(dl, "dbus_message_iter_init");
    g_dbus.iter_get_arg_type = (fn_dbus_message_iter_get_arg_type)dlsym(dl, "dbus_message_iter_get_arg_type");
    g_dbus.iter_next = (fn_dbus_message_iter_next)dlsym(dl, "dbus_message_iter_next");
    g_dbus.iter_recurse = (fn_dbus_message_iter_recurse)dlsym(dl, "dbus_message_iter_recurse");
    g_dbus.iter_get_basic = (fn_dbus_message_iter_get_basic)dlsym(dl, "dbus_message_iter_get_basic");
    g_dbus.send_and_block = (fn_dbus_connection_send_with_reply_and_block)dlsym(
        dl, "dbus_connection_send_with_reply_and_block");
    g_dbus.conn_unref = (fn_dbus_connection_unref)dlsym(dl, "dbus_connection_unref");
    if (!g_dbus.error_init || !g_dbus.error_free || !g_dbus.error_is_set ||
        !g_dbus.bus_get || !g_dbus.msg_new_call || !g_dbus.msg_unref ||
        !g_dbus.iter_init_append || !g_dbus.iter_append_basic ||
        !g_dbus.iter_init || !g_dbus.iter_get_arg_type || !g_dbus.iter_next ||
        !g_dbus.iter_recurse || !g_dbus.iter_get_basic ||
        !g_dbus.send_and_block || !g_dbus.conn_unref) {
        return false;
    }
    struct sd_dbus_error err;
    g_dbus.error_init(&err);
    g_dbus.bus = g_dbus.bus_get(1 /* DBUS_BUS_SYSTEM */, &err);
    if (!g_dbus.bus || g_dbus.error_is_set(&err)) {
        g_dbus.error_free(&err);
        if (g_dbus.bus) {
            g_dbus.conn_unref(g_dbus.bus);
            g_dbus.bus = NULL;
        }
        return false;
    }
    g_dbus.ok = true;
    return true;
}

static void *sfw_dbus_call(const char *path, const char *iface, const char *method,
                           const char *arg_types, const void *const *arg_ptrs) {
    if (!sd_dbus_ensure()) {
        return NULL;
    }
    void *msg = g_dbus.msg_new_call("com.nokia.SensorService", path, iface, method);
    if (!msg) {
        return NULL;
    }
    if (arg_types && arg_types[0] != '\0') {
        struct sd_dbus_iter it;
        g_dbus.iter_init_append(msg, &it);
        for (size_t i = 0; arg_types[i] != '\0'; i++) {
            if (!g_dbus.iter_append_basic(&it, (int)(unsigned char)arg_types[i], arg_ptrs[i])) {
                g_dbus.msg_unref(msg);
                return NULL;
            }
        }
    }
    struct sd_dbus_error err;
    g_dbus.error_init(&err);
    void *rep = g_dbus.send_and_block(g_dbus.bus, msg, 1200, &err);
    g_dbus.msg_unref(msg);
    if (!rep || g_dbus.error_is_set(&err)) {
        g_dbus.error_free(&err);
        if (rep) {
            g_dbus.msg_unref(rep);
        }
        return NULL;
    }
    return rep;
}

/* Keep the broker libc-only on systems without sensorfw. */
static float (*angle2)(float, float);
static float (*rootf)(float);
static float (*sine)(float), (*cosine)(float);
static int compass_slot = -1, accel_slot = -1, vector_slot = -1, gravity_slot = -1;
static struct sd_asensor_event gravity;

static void sfw_add_sensor(const char *plugin) {
    if (g_host_sensor_count >= MAX_HOST_SENSORS || !plugin) {
        return;
    }
    struct host_sensor s;
    memset(&s, 0, sizeof(s));
    s.sock_fd = -1;
    s.session_id = -1;
    s.interval_ms = 50;

    if (strcmp(plugin, "accelerometersensor") == 0) {
        s.handle = 1; s.android_type = 1;
        s.plugin = "accelerometersensor"; s.dbus_iface = "local.AccelerometerSensor";
        s.name = "Accelerometer Sensor"; s.string_type = "android.sensor.accelerometer";
        s.max_range = 39.24f; s.resolution = 0.001f; s.power_ma = 0.25f;
        s.min_delay_us = 10000; s.max_delay_us = 1000000; s.flags = 0U;
        s.fmt = SFW_FMT_ACCEL; s.rec_size = 24U;
    } else if (strcmp(plugin, "magnetometersensor") == 0) {
        s.handle = 2; s.android_type = 2;
        s.plugin = "magnetometersensor"; s.dbus_iface = "local.MagnetometerSensor";
        s.name = "Magnetometer Sensor"; s.string_type = "android.sensor.magnetic_field";
        s.max_range = 4900.0f; s.resolution = 0.1f; s.power_ma = 0.5f;
        s.min_delay_us = 20000; s.max_delay_us = 1000000; s.flags = 0U;
        s.fmt = SFW_FMT_MAG; s.rec_size = 40U;
    } else if (!strcmp(plugin, "compasssensor") || !strcmp(plugin, "rotationsensor")) {
        s.handle = 3; s.android_type = 3;
        s.plugin = "compasssensor"; s.dbus_iface = "local.CompassSensor";
        s.name = "Orientation Sensor"; s.string_type = "android.sensor.orientation";
        s.max_range = 360.0f; s.resolution = 0.1f; s.power_ma = 0.5f;
        s.min_delay_us = 20000; s.max_delay_us = 1000000; s.flags = 0U;
        s.fmt = SFW_FMT_COMPASS; s.rec_size = 24U;
        if (!strcmp(plugin, "rotationsensor")) {
            s.plugin = "rotationsensor"; s.dbus_iface = "local.RotationSensor";
            s.fmt = SFW_FMT_ROT;
        }
    } else if (strcmp(plugin, "gyroscopesensor") == 0) {
        s.handle = 4; s.android_type = 4;
        s.plugin = "gyroscopesensor"; s.dbus_iface = "local.GyroscopeSensor";
        s.name = "Gyroscope Sensor"; s.string_type = "android.sensor.gyroscope";
        s.max_range = 34.906f; s.resolution = 0.001f; s.power_ma = 0.6f;
        s.min_delay_us = 10000; s.max_delay_us = 1000000; s.flags = 0U;
        s.fmt = SFW_FMT_GYRO; s.rec_size = 24U;
    } else if (strcmp(plugin, "alssensor") == 0) {
        s.handle = 5; s.android_type = 5;
        s.plugin = "alssensor"; s.dbus_iface = "local.ALSSensor";
        s.name = "Light Sensor"; s.string_type = "android.sensor.light";
        s.max_range = 65535.0f; s.resolution = 1.0f; s.power_ma = 0.1f;
        s.min_delay_us = 0; s.max_delay_us = 0; s.flags = 2U; /* ON_CHANGE */
        s.fmt = SFW_FMT_ALS; s.rec_size = 16U;
    } else if (strcmp(plugin, "pressuresensor") == 0) {
        s.handle = 6; s.android_type = 6;
        s.plugin = "pressuresensor"; s.dbus_iface = "local.PressureSensor";
        s.name = "Pressure Sensor"; s.string_type = "android.sensor.pressure";
        s.max_range = 1100.0f; s.resolution = 0.01f; s.power_ma = 0.2f;
        s.min_delay_us = 20000; s.max_delay_us = 1000000; s.flags = 0U;
        s.fmt = SFW_FMT_PRESSURE; s.rec_size = 16U;
    } else if (strcmp(plugin, "proximitysensor") == 0) {
        s.handle = 8; s.android_type = 8;
        s.plugin = "proximitysensor"; s.dbus_iface = "local.ProximitySensor";
        s.name = "Proximity Sensor"; s.string_type = "android.sensor.proximity";
        s.max_range = 5.0f; s.resolution = 5.0f; s.power_ma = 0.2f;
        s.min_delay_us = 0; s.max_delay_us = 0; s.flags = 3U; /* WAKE_UP | ON_CHANGE */
        s.fmt = SFW_FMT_PROX; s.rec_size = 16U;
    } else {
        return;
    }
    for (size_t i = 0; i < g_host_sensor_count; i++) {
        if (g_host_sensors[i].handle == s.handle) {
            return;
        }
    }
    if (s.fmt == SFW_FMT_ACCEL) accel_slot = (int)g_host_sensor_count;
    if (s.fmt == SFW_FMT_COMPASS) compass_slot = (int)g_host_sensor_count;
    g_host_sensors[g_host_sensor_count++] = s;
}

static void sfw_add_gravity(void) {
    if (accel_slot >= 0 && g_host_sensor_count < MAX_HOST_SENSORS) {
        gravity_slot = (int)g_host_sensor_count++;
        g_host_sensors[gravity_slot] = (struct host_sensor){
            .handle = 9, .android_type = 9, .name = "Gravity Sensor",
            .string_type = "android.sensor.gravity", .fmt = SFW_FMT_GRAVITY,
            .max_range = 19.6133f, .resolution = 0.001f, .power_ma = 0.25f,
            .min_delay_us = 10000, .max_delay_us = 1000000,
            .sock_fd = -1, .session_id = -1
        };
    }
}

static void sfw_add_rotation_vector(void) {
    if (compass_slot >= 0 && accel_slot >= 0 && g_host_sensor_count < MAX_HOST_SENSORS) {
        void *math = dlopen("libm.so.6", RTLD_LAZY | RTLD_LOCAL);
        if (math) {
            angle2 = dlsym(math, "atan2f");
            rootf = dlsym(math, "sqrtf");
            sine = dlsym(math, "sinf");
            cosine = dlsym(math, "cosf");
        }
        if (angle2 && rootf && sine && cosine) {
            vector_slot = (int)g_host_sensor_count++;
            g_host_sensors[vector_slot] = (struct host_sensor){
                .handle = 11, .android_type = 11, .name = "Rotation Vector Sensor",
                .string_type = "android.sensor.rotation_vector", .fmt = SFW_FMT_VECTOR,
                .max_range = 1.f, .resolution = 0.0001f, .power_ma = 0.75f,
                .min_delay_us = 20000, .max_delay_us = 1000000,
                .sock_fd = -1, .session_id = -1
            };
        }
    }
}

static void sensorfw_discover_once(void) {
    if (g_host_sensors_discovered) {
        return;
    }
    g_host_sensors_discovered = true;
    /* Only probe sensorfwd when /run/sensord.sock exists (keeps VM/CI fast & 0 sensors). */
    if (access(SENSORD_SOCK_PATH, R_OK | W_OK) != 0) {
        return;
    }
    void *rep = sfw_dbus_call("/SensorManager", "local.SensorManager",
                              "availableSensorPlugins", NULL, NULL);
    if (!rep) {
        return;
    }
    bool has_rotation = false;
    struct sd_dbus_iter it, sub;
    if (g_dbus.iter_init(rep, &it) && g_dbus.iter_get_arg_type(&it) == 'a') {
        g_dbus.iter_recurse(&it, &sub);
        while (g_dbus.iter_get_arg_type(&sub) == 's') {
            const char *name = NULL;
            g_dbus.iter_get_basic(&sub, &name);
            if (name && !strcmp(name, "rotationsensor")) has_rotation = true;
            else sfw_add_sensor(name);
            g_dbus.iter_next(&sub);
        }
    }
    g_dbus.msg_unref(rep);
    if (compass_slot < 0 && has_rotation) sfw_add_sensor("rotationsensor");
    sfw_add_gravity();
    sfw_add_rotation_vector();
    if (g_host_sensor_count > 0U) {
        fprintf(stderr, "SDSENSOR=discovered|backend=sensorfw|count=%zu\n",
                g_host_sensor_count);
    }
}

static int find_host_sensor_slot(int32_t handle) {
    for (size_t i = 0; i < g_host_sensor_count; i++) {
        if (g_host_sensors[i].handle == handle) {
            return (int)i;
        }
    }
    return -1;
}

static void sfw_emit_to_conn(const struct sensor_conn *conn,
                             const struct sd_asensor_event *ev) {
    if (conn->send_fd < 0) {
        return;
    }
    (void)sendto(conn->send_fd, ev, sizeof(*ev), MSG_DONTWAIT | MSG_NOSIGNAL,
                 NULL, 0);
}

static void sfw_broadcast_event(size_t slot, const struct sd_asensor_event *ev) {
    uint32_t bit = 1U << slot;
    for (size_t i = 0; i < g_sensor_conn_count; i++) {
        if ((g_sensor_conns[i].enabled_mask & bit) != 0U) {
            sfw_emit_to_conn(&g_sensor_conns[i], ev);
        }
    }
}

static void sfw_push_initial_onchange(size_t slot, const struct sensor_conn *conn) {
    const struct host_sensor *s = &g_host_sensors[slot];
    char obj_path[96];
    snprintf(obj_path, sizeof(obj_path), "/SensorManager/%s", s->plugin);
    struct sd_asensor_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.version = (int32_t)sizeof(ev);
    ev.sensor = s->handle;
    ev.type = s->android_type;
    ev.timestamp = now_boottime_ns();

    if (s->fmt == SFW_FMT_ALS) {
        void *rep = sfw_dbus_call(obj_path, s->dbus_iface, "lux", NULL, NULL);
        if (!rep) return;
        struct sd_dbus_iter it, sub;
        if (g_dbus.iter_init(rep, &it) && g_dbus.iter_get_arg_type(&it) == 'r') {
            g_dbus.iter_recurse(&it, &sub);
            if (g_dbus.iter_get_arg_type(&sub) == 't' && g_dbus.iter_next(&sub) &&
                g_dbus.iter_get_arg_type(&sub) == 'u') {
                uint32_t lux = 0;
                g_dbus.iter_get_basic(&sub, &lux);
                ev.u.data[0] = (float)lux;
                sfw_emit_to_conn(conn, &ev);
            }
        }
        g_dbus.msg_unref(rep);
    } else if (s->fmt == SFW_FMT_PROX) {
        void *rep = sfw_dbus_call(obj_path, s->dbus_iface, "proximityReflectance", NULL, NULL);
        if (!rep) return;
        struct sd_dbus_iter it, sub;
        if (g_dbus.iter_init(rep, &it) && g_dbus.iter_get_arg_type(&it) == 'r') {
            g_dbus.iter_recurse(&it, &sub);
            if (g_dbus.iter_get_arg_type(&sub) == 't' && g_dbus.iter_next(&sub) &&
                g_dbus.iter_get_arg_type(&sub) == 'u' && g_dbus.iter_next(&sub) &&
                g_dbus.iter_get_arg_type(&sub) == 'b') {
                uint32_t within = 0;
                g_dbus.iter_get_basic(&sub, &within);
                ev.u.data[0] = within ? 0.0f : 5.0f;
                sfw_emit_to_conn(conn, &ev);
            }
        }
        g_dbus.msg_unref(rep);
    } else if (s->fmt == SFW_FMT_PRESSURE) {
        void *rep = sfw_dbus_call(obj_path, s->dbus_iface, "pressure", NULL, NULL);
        if (!rep) return;
        struct sd_dbus_iter it, sub;
        if (g_dbus.iter_init(rep, &it) && g_dbus.iter_get_arg_type(&it) == 'r') {
            g_dbus.iter_recurse(&it, &sub);
            if (g_dbus.iter_get_arg_type(&sub) == 't' && g_dbus.iter_next(&sub) &&
                g_dbus.iter_get_arg_type(&sub) == 'u') {
                uint32_t pa = 0;
                g_dbus.iter_get_basic(&sub, &pa);
                if (pa > 0U) {
                    ev.u.data[0] = (float)pa * 0.01f;
                    sfw_emit_to_conn(conn, &ev);
                }
            }
        }
        g_dbus.msg_unref(rep);
    }
}

static void sfw_end_stream(size_t slot, bool peer_lost) {
    if ((int)slot == accel_slot) gravity.timestamp = 0;
    struct host_sensor *s = &g_host_sensors[slot];
    if (s->sock_fd >= 0) {
        if (g_epoll_fd >= 0) {
            (void)epoll_ctl(g_epoll_fd, EPOLL_CTL_DEL, s->sock_fd, NULL);
        }
    }
    /* sensorfwd drops the session on peer close. Keep our end connected
     * until it has processed both calls, unless it already disconnected. */
    if (!peer_lost && s->session_id >= 0) {
        char obj_path[96];
        snprintf(obj_path, sizeof(obj_path), "/SensorManager/%s", s->plugin);
        int32_t sid = s->session_id;
        int64_t pid64 = (int64_t)g_my_pid;
        const void *stop_args[1] = { &sid };
        void *r1 = sfw_dbus_call(obj_path, s->dbus_iface, "stop", "i", stop_args);
        if (r1) g_dbus.msg_unref(r1);
        const char *pl = s->plugin;
        const void *rel_args[3] = { &pl, &sid, &pid64 };
        void *r2 = sfw_dbus_call("/SensorManager", "local.SensorManager",
                                 "releaseSensor", "six", rel_args);
        if (r2) g_dbus.msg_unref(r2);
    }
    if (s->sock_fd >= 0) close(s->sock_fd);
    s->sock_fd = s->session_id = -1;
    s->rx_used = 0U;
    s->rx_remaining = 0U;
    s->rx_in_batch = false;
}

static void sfw_stop_stream(size_t slot) {
    sfw_end_stream(slot, false);
}

static bool sfw_start_stream(size_t slot, int32_t interval_ms) {
    struct host_sensor *s = &g_host_sensors[slot];
    if (s->sock_fd >= 0 && s->session_id >= 0) {
        return true;
    }
    const char *pl = s->plugin;
    const void *load_args[1] = { &pl };
    void *r_load = sfw_dbus_call("/SensorManager", "local.SensorManager",
                                 "loadPlugin", "s", load_args);
    if (r_load) g_dbus.msg_unref(r_load);

    int64_t pid64 = (int64_t)g_my_pid;
    const void *req_args[2] = { &pl, &pid64 };
    void *r_req = sfw_dbus_call("/SensorManager", "local.SensorManager",
                                "requestSensor", "sx", req_args);
    if (!r_req) {
        return false;
    }
    int32_t sid = -1;
    struct sd_dbus_iter it;
    if (g_dbus.iter_init(r_req, &it) && g_dbus.iter_get_arg_type(&it) == 'i') {
        g_dbus.iter_get_basic(&it, &sid);
    }
    g_dbus.msg_unref(r_req);
    if (sid < 0) {
        return false;
    }
    s->session_id = sid;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        sfw_stop_stream(slot);
        return false;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SENSORD_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        sfw_stop_stream(slot);
        return false;
    }
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    s->sock_fd = fd;
    if (send(fd, &sid, sizeof(sid), MSG_NOSIGNAL) != (ssize_t)sizeof(sid)) {
        sfw_stop_stream(slot);
        return false;
    }
    uint8_t ack = 0;
    ssize_t received = recv(fd, &ack, 1, 0);
    if (received != 1) {
        sfw_end_stream(slot, !received || errno == ECONNRESET);
        return false;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    s->rx_used = 0U;
    s->rx_remaining = 0U;
    s->rx_in_batch = false;

    if (g_epoll_fd >= 0) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = EPOLL_TAG_SENSOR_BASE + (uint64_t)slot;
        if (epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
            sfw_stop_stream(slot);
            return false;
        }
    }

    char obj_path[96];
    snprintf(obj_path, sizeof(obj_path), "/SensorManager/%s", s->plugin);
    uint32_t override_true = 1U;
    const void *ov_args[2] = { &sid, &override_true };
    void *r_ov = sfw_dbus_call(obj_path, s->dbus_iface, "setStandbyOverride", "ib", ov_args);
    if (r_ov) g_dbus.msg_unref(r_ov);

    if (interval_ms < 10) interval_ms = 10;
    if (interval_ms > 1000) interval_ms = 1000;
    s->interval_ms = interval_ms;
    const void *int_args[2] = { &sid, &interval_ms };
    void *r_int = sfw_dbus_call(obj_path, s->dbus_iface, "setInterval", "ii", int_args);
    if (r_int) g_dbus.msg_unref(r_int);

    const void *start_args[1] = { &sid };
    void *r_st = sfw_dbus_call(obj_path, s->dbus_iface, "start", "i", start_args);
    if (r_st) g_dbus.msg_unref(r_st);

    fprintf(stderr, "SDSENSOR=stream_started|plugin=%s|handle=%d|sid=%d|interval_ms=%d\n",
            s->plugin, s->handle, sid, interval_ms);
    return true;
}

static void sensorfw_sync_active_streams(void) {
    /* Shared sources run at the fastest active subscriber's rate. */
    for (size_t slot = 0; slot < g_host_sensor_count; slot++) {
        struct host_sensor *s = &g_host_sensors[slot];
        if (s->session_id < 0) continue;
        uint32_t mask = 1U << slot;
        if (vector_slot >= 0 && ((int)slot == accel_slot || (int)slot == compass_slot))
            mask |= (1U << compass_slot) | (1U << vector_slot);
        if (gravity_slot >= 0 && (int)slot == accel_slot)
            mask |= (1U << gravity_slot);
        int32_t fastest = INT32_MAX;
        for (size_t i = 0; i < g_sensor_conn_count; i++) {
            struct sensor_conn *conn = &g_sensor_conns[i];
            for (size_t j = 0; j < g_host_sensor_count; j++)
                if ((conn->enabled_mask & mask & (1U << j)) && conn->interval_ms[j] < fastest)
                    fastest = conn->interval_ms[j];
        }
        if (fastest == INT32_MAX) {
            sfw_stop_stream(slot);
        } else if (fastest != s->interval_ms) {
            char path[96];
            snprintf(path, sizeof(path), "/SensorManager/%s", s->plugin);
            const void *args[] = { &s->session_id, &fastest };
            void *r = sfw_dbus_call(path, s->dbus_iface, "setInterval", "ii", args);
            if (r) {
                s->interval_ms = fastest;
                g_dbus.msg_unref(r);
            }
        }
    }
}

static int32_t sfw_interval(int64_t ns) {
    if (ns <= 0) return 50;
    if (ns < 10000000LL) return 10;
    if (ns > 1000000000LL) return 1000;
    return (int32_t)(ns / 1000000LL);
}

static int8_t sfw_accuracy(const uint8_t *field) {
    int32_t level;
    memcpy(&level, field, sizeof(level));
    return level >= 0 && level <= 3 ? (int8_t)level : 0;
}

static void sfw_heading(struct sd_asensor_event *ev, const uint8_t *rec) {
    int32_t degrees;
    memcpy(&degrees, rec + 8, 4);
    if (degrees < 0 || degrees > 360) return;
    const float rad = 0.01745329252f;
    ev->u.vec.x = (float)(degrees % 360);
    ev->u.vec.status = sfw_accuracy(rec + 20);
    if (vector_slot < 0) {
        sfw_broadcast_event(compass_slot, ev);
        return;
    }
    if (!gravity.timestamp) return;
    float x = gravity.u.vec.x, y = gravity.u.vec.y, z = gravity.u.vec.z;
    if (!(x*x + y*y + z*z > 1.f)) return;
    float pitch = angle2(-y, rootf(x*x + z*z));
    float roll = angle2(-x, z);
    ev->u.vec.y = pitch / rad;
    ev->u.vec.z = roll / rad;
    sfw_broadcast_event(compass_slot, ev);

    /* Android device-to-world rotation Rz(-azimuth) Rx(-pitch) Ry(roll). */
    float a = -ev->u.vec.x * rad / 2, b = -pitch / 2, c = roll / 2;
    float sa = sine(a), ca = cosine(a), sb = sine(b), cb = cosine(b);
    float sc = sine(c), cc = cosine(c);
    ev->sensor = ev->type = 11;
    ev->u.data[0] = ca*sb*cc - sa*cb*sc;
    ev->u.data[1] = ca*cb*sc + sa*sb*cc;
    ev->u.data[2] = sa*cb*cc + ca*sb*sc;
    ev->u.data[3] = ca*cb*cc - sa*sb*sc;
    if (ev->u.data[3] < 0)
        for (int i = 0; i < 4; ++i) ev->u.data[i] = -ev->u.data[i];
    ev->u.data[4] = -1.f; /* no heading uncertainty estimate */
    sfw_broadcast_event(vector_slot, ev);
}

static void sfw_decode_and_broadcast(size_t slot, const uint8_t *rec) {
    const struct host_sensor *s = &g_host_sensors[slot];
    struct sd_asensor_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.version = (int32_t)sizeof(ev);
    ev.sensor = s->handle;
    ev.type = s->android_type;
    ev.timestamp = now_boottime_ns();

    if (s->fmt == SFW_FMT_ACCEL) {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        memcpy(&x, rec + 8, 4);
        memcpy(&y, rec + 12, 4);
        memcpy(&z, rec + 16, 4);
        /* sensorfw reports milli-g; Android TYPE_ACCELEROMETER expects m/s^2. */
        const float k = 9.80665f / 1000.0f;
        ev.u.vec.x = x * k;
        ev.u.vec.y = y * k;
        ev.u.vec.z = z * k;
        ev.u.vec.status = 3;
        if (!gravity.timestamp) {
            gravity = ev;
        } else {
            gravity.version = ev.version;
            gravity.timestamp = ev.timestamp;
            gravity.u.vec.x = 0.8f * gravity.u.vec.x + 0.2f * ev.u.vec.x;
            gravity.u.vec.y = 0.8f * gravity.u.vec.y + 0.2f * ev.u.vec.y;
            gravity.u.vec.z = 0.8f * gravity.u.vec.z + 0.2f * ev.u.vec.z;
            gravity.u.vec.status = 3;
        }
        sfw_broadcast_event(slot, &ev);
        if (gravity_slot >= 0) {
            gravity.sensor = 9;
            gravity.type = 9;
            sfw_broadcast_event((size_t)gravity_slot, &gravity);
        }
        return;
    } else if (s->fmt == SFW_FMT_GYRO) {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        memcpy(&x, rec + 8, 4);
        memcpy(&y, rec + 12, 4);
        memcpy(&z, rec + 16, 4);
        /* sensorfw reports milli-deg/s; Android TYPE_GYROSCOPE expects rad/s. */
        const float k = 3.14159265f / 180000.0f;
        ev.u.vec.x = x * k;
        ev.u.vec.y = y * k;
        ev.u.vec.z = z * k;
        ev.u.vec.status = 3;
    } else if (s->fmt == SFW_FMT_MAG) {
        int32_t x = 0, y = 0, z = 0;
        memcpy(&x, rec + 8, 4);
        memcpy(&y, rec + 12, 4);
        memcpy(&z, rec + 16, 4);
        /* sensorfw reports nT; Android TYPE_MAGNETIC_FIELD expects uT. */
        ev.u.vec.x = (float)x * 0.001f;
        ev.u.vec.y = (float)y * 0.001f;
        ev.u.vec.z = (float)z * 0.001f;
        ev.u.vec.status = sfw_accuracy(rec + 32);
    } else if (s->fmt == SFW_FMT_ROT) {
        memcpy(ev.u.data, rec + 8, 3 * sizeof(float));
        ev.u.vec.status = 3;
    } else if (s->fmt == SFW_FMT_COMPASS) {
        sfw_heading(&ev, rec);
        return;
    } else if (s->fmt == SFW_FMT_ALS) {
        uint32_t lux = 0;
        memcpy(&lux, rec + 8, 4);
        ev.u.data[0] = (float)lux;
    } else if (s->fmt == SFW_FMT_PROX) {
        uint32_t val = 0;
        memcpy(&val, rec + 8, 4);
        uint8_t within = rec[12];
        ev.u.data[0] = (within != 0U || val == 0U) ? 0.0f : 5.0f;
    } else if (s->fmt == SFW_FMT_PRESSURE) {
        uint32_t pa = 0;
        memcpy(&pa, rec + 8, 4);
        ev.u.data[0] = (float)pa * 0.01f;
    }
    sfw_broadcast_event(slot, &ev);
}

static void handle_sensor_socket_event(size_t slot) {
    if (slot >= g_host_sensor_count) {
        return;
    }
    struct host_sensor *s = &g_host_sensors[slot];
    if (s->sock_fd < 0) {
        return;
    }
    for (;;) {
        size_t avail = sizeof(s->rx_buf) - s->rx_used;
        if (avail == 0U) {
            s->rx_used = 0U;
            s->rx_in_batch = false;
            avail = sizeof(s->rx_buf);
        }
        ssize_t n = recv(s->sock_fd, s->rx_buf + s->rx_used, avail, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            sfw_end_stream(slot, errno == ECONNRESET || errno == ENOTCONN);
            return;
        }
        if (n == 0) {
            sfw_end_stream(slot, true);
            return;
        }
        s->rx_used += (size_t)n;
        size_t off = 0U;
        for (;;) {
            if (!s->rx_in_batch) {
                if (s->rx_used - off < 4U) {
                    break;
                }
                uint32_t cnt = 0U;
                memcpy(&cnt, s->rx_buf + off, 4U);
                off += 4U;
                if (cnt == 0U || cnt > 1024U) {
                    continue;
                }
                s->rx_remaining = cnt;
                s->rx_in_batch = true;
            }
            if (s->rx_used - off < s->rec_size) {
                break;
            }
            sfw_decode_and_broadcast(slot, s->rx_buf + off);
            off += s->rec_size;
            s->rx_remaining--;
            if (s->rx_remaining == 0U) {
                s->rx_in_batch = false;
            }
        }
        if (off > 0U) {
            size_t rem = s->rx_used - off;
            if (rem > 0U) {
                memmove(s->rx_buf, s->rx_buf + off, rem);
            }
            s->rx_used = rem;
        }
    }
}

static bool flat_put_bytes(uint8_t *dst, size_t cap, size_t *pos,
                           const void *src, size_t len) {
    if (*pos + len > cap) {
        return false;
    }
    memcpy(dst + *pos, src, len);
    *pos += len;
    return true;
}

static bool flat_put_i32(uint8_t *dst, size_t cap, size_t *pos, int32_t v) {
    return flat_put_bytes(dst, cap, pos, &v, 4U);
}

static bool flat_put_u32(uint8_t *dst, size_t cap, size_t *pos, uint32_t v) {
    return flat_put_bytes(dst, cap, pos, &v, 4U);
}

static bool flat_put_f32(uint8_t *dst, size_t cap, size_t *pos, float v) {
    return flat_put_bytes(dst, cap, pos, &v, 4U);
}

static bool flat_put_str8(uint8_t *dst, size_t cap, size_t *pos, const char *s) {
    uint32_t len = s ? (uint32_t)strlen(s) : 0U;
    if (!flat_put_u32(dst, cap, pos, len)) {
        return false;
    }
    if (len > 0U && !flat_put_bytes(dst, cap, pos, s, len)) {
        return false;
    }
    uint32_t pad = (4U - (len & 3U)) & 3U;
    static const uint8_t zeros[4] = { 0, 0, 0, 0 };
    if (pad > 0U && !flat_put_bytes(dst, cap, pos, zeros, pad)) {
        return false;
    }
    return true;
}

static bool pout_write_flattened_sensor(struct parcel_out *reply,
                                        const struct host_sensor *s) {
    uint8_t buf[384];
    size_t pos = 0U;
    if (!flat_put_str8(buf, sizeof(buf), &pos, s->name) ||
        !flat_put_str8(buf, sizeof(buf), &pos, "Android") ||
        !flat_put_i32(buf, sizeof(buf), &pos, 1) ||          /* mVersion */
        !flat_put_i32(buf, sizeof(buf), &pos, s->handle) ||  /* mHandle */
        !flat_put_i32(buf, sizeof(buf), &pos, s->android_type) ||
        !flat_put_f32(buf, sizeof(buf), &pos, 0.0f) ||       /* mMinValue */
        !flat_put_f32(buf, sizeof(buf), &pos, s->max_range) ||
        !flat_put_f32(buf, sizeof(buf), &pos, s->resolution) ||
        !flat_put_f32(buf, sizeof(buf), &pos, s->power_ma) ||
        !flat_put_i32(buf, sizeof(buf), &pos, s->min_delay_us) ||
        !flat_put_u32(buf, sizeof(buf), &pos, 0U) ||         /* fifoReserved */
        !flat_put_u32(buf, sizeof(buf), &pos, 0U) ||         /* fifoMax */
        !flat_put_str8(buf, sizeof(buf), &pos, s->string_type) ||
        !flat_put_str8(buf, sizeof(buf), &pos, "")) {        /* mRequiredPermission */
        return false;
    }
    /* Exact 29-byte (0x1d) unaligned API 28 tail required by libsensor.so:
     * u8 runtimeOp (0), i32 appOp (-1), i32 maxDelayUs, u32 flags, u8 uuid[16]. */
    uint8_t runtime_op = 0U;
    uint8_t uuid[16];
    memset(uuid, 0, sizeof(uuid));
    if (!flat_put_bytes(buf, sizeof(buf), &pos, &runtime_op, 1U) ||
        !flat_put_i32(buf, sizeof(buf), &pos, -1) ||
        !flat_put_i32(buf, sizeof(buf), &pos, s->max_delay_us) ||
        !flat_put_u32(buf, sizeof(buf), &pos, s->flags) ||
        !flat_put_bytes(buf, sizeof(buf), &pos, uuid, sizeof(uuid))) {
        return false;
    }
    if (!pout_write_i32(reply, (int32_t)pos) ||
        !pout_write_bytes(reply, buf, pos)) {
        return false;
    }
    size_t pad = (4U - (pos & 3U)) & 3U;
    static const uint8_t zeros[4] = { 0, 0, 0, 0 };
    if (pad > 0U && !pout_write_bytes(reply, zeros, pad)) {
        return false;
    }
    return true;
}

/* -------------------- Transaction Handlers -------------------- */

static void handle_service_manager(const struct binder_transaction_data *txn,
                                   struct parcel_in *in,
                                   struct bc_buf *bc,
                                   struct parcel_out *reply,
                                   bool *send_parcel,
                                   int32_t *reply_status) {
    if (txn->code == INTERFACE_TRANSACTION) {
        if (pout_write_string16_utf8(reply, DESC_SERVICE_MANAGER)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }
    if (txn->code == PING_TRANSACTION) {
        *send_parcel = true;
        return;
    }

    if (txn->code != GET_SERVICE_TRANSACTION &&
        txn->code != CHECK_SERVICE_TRANSACTION &&
        txn->code != ADD_SERVICE_TRANSACTION &&
        txn->code != LIST_SERVICES_TRANSACTION &&
        txn->code != LIST_BY_PREFIX_TRANSACTION) {
        *reply_status = STATUS_UNKNOWN_TRANSACTION;
        return;
    }

    if ((uid_t)txn->sender_euid != g_my_uid) {
        *reply_status = STATUS_ERROR;
        return;
    }
    if (!pin_enforce_interface(in, DESC_SERVICE_MANAGER)) {
        *reply_status = STATUS_ERROR;
        return;
    }

    if (txn->code == GET_SERVICE_TRANSACTION ||
        txn->code == CHECK_SERVICE_TRANSACTION) {
        char name[MAX_SERVICE_NAME_LEN];
        bool is_null = true;
        if (!pin_read_string16_utf8(in, name, sizeof(name), &is_null)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        if (is_null) {
            if (pout_write_null_binder(reply)) {
                *send_parcel = true;
            } else {
                *reply_status = STATUS_ERROR;
            }
            return;
        }
        if (strcmp(name, "sensorservice") == 0) {
            if (pout_write_local_binder(reply, NODE_SENSOR_SERVER)) {
                *send_parcel = true;
            } else {
                *reply_status = STATUS_ERROR;
            }
            return;
        }
        if (is_private_name(name)) {
            struct service_entry *entry = find_service(name);
            if (entry) {
                if (pout_write_handle(reply, entry->handle)) {
                    *send_parcel = true;
                } else {
                    *reply_status = STATUS_ERROR;
                }
                return;
            }
        }
        if (pout_write_null_binder(reply)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }

    if (txn->code == ADD_SERVICE_TRANSACTION) {
        char name[MAX_SERVICE_NAME_LEN];
        name[0] = '\0';
        bool is_null = true;
        if (!pin_read_string16_utf8(in, name, sizeof(name), &is_null) ||
            is_null || !is_private_name(name)) {
            fprintf(stderr,
                    "SDBINDER=add_service_rejected|reason=invalid_name|name=%s|pid=%d\n",
                    is_null ? "<null>" : name, (int)txn->sender_pid);
            *reply_status = STATUS_ERROR;
            return;
        }
        struct flat_binder_object obj;
        bool has_offset = false;
        if (!pin_read_binder(in, &obj, &has_offset) || !has_offset ||
            obj.hdr.type != BINDER_TYPE_HANDLE || obj.handle == 0U) {
            fprintf(stderr,
                    "SDBINDER=add_service_rejected|reason=invalid_binder|name=%s|pid=%d\n",
                    name, (int)txn->sender_pid);
            *reply_status = STATUS_ERROR;
            return;
        }
        /* Consume optional allowIsolated and dumpPriority ints. */
        int32_t tmp = 0;
        (void)pin_read_i32(in, &tmp);
        (void)pin_read_i32(in, &tmp);

        struct service_entry *existing = find_service(name);
        if (existing) {
            if (existing->handle != obj.handle) {
                if (existing->pid > 0 && existing->pid == (pid_t)txn->sender_pid) {
                    uint32_t old_handle = existing->handle;
                    binder_uintptr_t old_cookie = existing->death_cookie;
                    existing->handle = 0U;
                    bool old_still_shared = (find_service_by_handle(old_handle) != NULL);

                    struct service_entry *new_shared = find_service_by_handle(obj.handle);
                    bool has_new_shared = (new_shared != NULL);
                    binder_uintptr_t new_cookie = has_new_shared ? new_shared->death_cookie : 0U;
                    if (!has_new_shared) {
                        new_cookie = g_next_death_cookie++;
                        if (new_cookie < DEATH_COOKIE_BASE) {
                            new_cookie = DEATH_COOKIE_BASE;
                            g_next_death_cookie = new_cookie + 1U;
                        }
                    }
                    existing->handle = obj.handle;
                    existing->death_cookie = new_cookie;
                    existing->pid = txn->sender_pid;

                    if (!has_new_shared) {
                        uint32_t handle = obj.handle;
                        struct binder_handle_cookie hc = {
                            .handle = handle,
                            .cookie = new_cookie,
                        };
                        (void)bc_append_cmd(bc, BC_INCREFS, &handle, sizeof(handle));
                        (void)bc_append_cmd(bc, BC_ACQUIRE, &handle, sizeof(handle));
                        (void)bc_append_cmd(bc, BC_REQUEST_DEATH_NOTIFICATION, &hc,
                                            sizeof(hc));
                    }
                    if (!old_still_shared && old_handle != 0U) {
                        struct binder_handle_cookie old_hc = {
                            .handle = old_handle,
                            .cookie = old_cookie,
                        };
                        (void)bc_append_cmd(bc, BC_CLEAR_DEATH_NOTIFICATION,
                                            &old_hc, sizeof(old_hc));
                        (void)bc_append_cmd(bc, BC_RELEASE, &old_handle,
                                            sizeof(old_handle));
                        (void)bc_append_cmd(bc, BC_DECREFS, &old_handle,
                                            sizeof(old_handle));
                    }
                    fprintf(stderr, "SDBINDER=endpoint_registered|name=%s|pid=%d\n",
                            existing->name, (int)txn->sender_pid);
                    *send_parcel = true;
                    return;
                }
                fprintf(stderr,
                        "SDBINDER=add_service_duplicate|name=%s|existing_handle=%u|new_handle=%u|pid=%d\n",
                        existing->name, existing->handle, obj.handle,
                        (int)txn->sender_pid);
                if (pout_write_exception(
                        reply, EX_ILLEGAL_STATE,
                        "Private process endpoint already registered")) {
                    *send_parcel = true;
                } else {
                    *reply_status = STATUS_ERROR;
                }
                return;
            }
            existing->pid = txn->sender_pid;
            fprintf(stderr, "SDBINDER=endpoint_registered|name=%s|pid=%d\n",
                    existing->name, (int)txn->sender_pid);
            *send_parcel = true;
            return;
        }

        /* Check for an already-registered service sharing this IBinder handle
         * (e.g. multi-authority ContentProvider) BEFORE adding a new slot. */
        struct service_entry *shared = find_service_by_handle(obj.handle);
        bool has_shared = (shared != NULL);
        binder_uintptr_t death_cookie = has_shared ? shared->death_cookie : 0U;

        struct service_entry *entry = add_service_slot();
        if (!entry) {
            fprintf(stderr,
                    "SDBINDER=add_service_rejected|reason=oom|name=%s|pid=%d\n",
                    name, (int)txn->sender_pid);
            *reply_status = STATUS_ERROR;
            return;
        }
        if (!has_shared) {
            death_cookie = g_next_death_cookie++;
            if (death_cookie < DEATH_COOKIE_BASE) {
                death_cookie = DEATH_COOKIE_BASE;
                g_next_death_cookie = death_cookie + 1U;
            }
        }
        snprintf(entry->name, sizeof(entry->name), "%s", name);
        entry->handle = obj.handle;
        entry->pid = txn->sender_pid;
        entry->death_cookie = death_cookie;
        entry->is_process = (strncmp(name, "saidroid.process.", 17U) == 0);

        if (!has_shared) {
            /* Retain handle & link to death BEFORE BC_FREE_BUFFER is emitted. */
            uint32_t handle = obj.handle;
            struct binder_handle_cookie hc = {
                .handle = handle,
                .cookie = death_cookie,
            };
            (void)bc_append_cmd(bc, BC_INCREFS, &handle, sizeof(handle));
            (void)bc_append_cmd(bc, BC_ACQUIRE, &handle, sizeof(handle));
            (void)bc_append_cmd(bc, BC_REQUEST_DEATH_NOTIFICATION, &hc,
                                sizeof(hc));
        }

        fprintf(stderr, "SDBINDER=endpoint_registered|name=%s|pid=%d\n",
                entry->name, (int)txn->sender_pid);
        *send_parcel = true;
        return;
    }

    if (txn->code == LIST_SERVICES_TRANSACTION) {
        int32_t index = 0;
        if (!pin_read_i32(in, &index)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        int32_t dump_flags = 0;
        (void)pin_read_i32(in, &dump_flags);
        (void)dump_flags;

        size_t total = 1U + g_service_count;
        if (index < 0 || (size_t)index >= total) {
            *reply_status = STATUS_ERROR;
            return;
        }
        const char *service_name =
            (index == 0) ? "sensorservice" : g_services[(size_t)index - 1U].name;
        if (pout_write_string16_utf8(reply, service_name)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }

    if (txn->code == LIST_BY_PREFIX_TRANSACTION) {
        char prefix[MAX_SERVICE_NAME_LEN];
        char exclude[MAX_SERVICE_NAME_LEN];
        bool prefix_null = true;
        bool exclude_null = true;
        if (!pin_read_string16_utf8(in, prefix, sizeof(prefix), &prefix_null) ||
            prefix_null) {
            *reply_status = STATUS_ERROR;
            return;
        }
        if (!pin_read_string16_utf8(in, exclude, sizeof(exclude),
                                    &exclude_null)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        size_t prefix_len = strlen(prefix);
        int32_t count = 0;
        for (size_t i = 0; i < g_service_count; i++) {
            if (strncmp(g_services[i].name, prefix, prefix_len) != 0) {
                continue;
            }
            if (!exclude_null && strcmp(g_services[i].name, exclude) == 0) {
                continue;
            }
            count++;
        }
        if (!pout_write_i32(reply, count)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        for (size_t i = 0; i < g_service_count; i++) {
            if (strncmp(g_services[i].name, prefix, prefix_len) != 0) {
                continue;
            }
            if (!exclude_null && strcmp(g_services[i].name, exclude) == 0) {
                continue;
            }
            if (!pout_write_handle(reply, g_services[i].handle)) {
                *reply_status = STATUS_ERROR;
                return;
            }
        }
        *send_parcel = true;
        return;
    }
}

static void handle_sensor_server(const struct binder_transaction_data *txn,
                                 struct parcel_in *in,
                                 struct parcel_out *reply,
                                 bool *send_parcel,
                                 int32_t *reply_status) {
    if (txn->code == INTERFACE_TRANSACTION) {
        if (pout_write_string16_utf8(reply, DESC_SENSOR_SERVER)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }
    if (txn->code == PING_TRANSACTION) {
        *send_parcel = true;
        return;
    }
    if (txn->code < 1U || txn->code > 6U) {
        *reply_status = STATUS_UNKNOWN_TRANSACTION;
        return;
    }
    if ((uid_t)txn->sender_euid != g_my_uid) {
        *reply_status = STATUS_ERROR;
        return;
    }
    if (!pin_enforce_interface(in, DESC_SENSOR_SERVER)) {
        *reply_status = STATUS_ERROR;
        return;
    }

    if (txn->code == 1U || txn->code == 4U) {
        bool is_null = true;
        if (!pin_read_string16_utf8(in, NULL, 0, &is_null)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        if (txn->code == 4U) {
            if (pout_write_i32(reply, 0)) {
                *send_parcel = true;
            } else {
                *reply_status = STATUS_ERROR;
            }
            return;
        }
        sensorfw_discover_once();
        if (!pout_write_i32(reply, (int32_t)g_host_sensor_count)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        for (size_t i = 0; i < g_host_sensor_count; i++) {
            if (!pout_write_flattened_sensor(reply, &g_host_sensors[i])) {
                *reply_status = STATUS_ERROR;
                return;
            }
        }
        *send_parcel = true;
        return;
    }
    if (txn->code == 2U) {
        if (!pin_skip_string8(in)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        int32_t mode = 0;
        if (!pin_read_i32(in, &mode)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        bool is_null = true;
        if (!pin_read_string16_utf8(in, NULL, 0, &is_null)) {
            *reply_status = STATUS_ERROR;
            return;
        }
        if (mode != 0 || !pid_has_process_endpoint(txn->sender_pid)) {
            if (pout_write_null_binder(reply)) {
                *send_parcel = true;
            } else {
                *reply_status = STATUS_ERROR;
            }
            return;
        }
        struct sensor_conn *conn = create_sensor_conn(txn->sender_pid);
        if (!conn) {
            *reply_status = STATUS_ERROR;
            return;
        }
        if (pout_write_local_binder(reply, conn->node_id)) {
            *send_parcel = true;
        } else {
            size_t idx = 0;
            if (find_sensor_conn_index(conn->node_id, &idx)) {
                close_sensor_conn_at(idx);
            }
            *reply_status = STATUS_ERROR;
        }
        return;
    }
    if (txn->code == 3U) {
        if (pout_write_i32(reply, 0)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }
    if (txn->code == 5U) {
        if (pout_write_null_binder(reply)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }
    /* Code 6: INVALID_OPERATION (-38), no operation parameters. */
    if (pout_write_i32(reply, -38)) {
        *send_parcel = true;
    } else {
        *reply_status = STATUS_ERROR;
    }
}

static void handle_sensor_conn(const struct binder_transaction_data *txn,
                               struct parcel_in *in,
                               struct parcel_out *reply,
                               bool *send_parcel,
                               int32_t *reply_status) {
    if (txn->code == INTERFACE_TRANSACTION) {
        if (pout_write_string16_utf8(reply, DESC_SENSOR_CONN)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }
    if (txn->code == PING_TRANSACTION) {
        *send_parcel = true;
        return;
    }
    if (txn->code < 1U || txn->code > 6U) {
        *reply_status = STATUS_UNKNOWN_TRANSACTION;
        return;
    }
    if ((uid_t)txn->sender_euid != g_my_uid) {
        *reply_status = STATUS_ERROR;
        return;
    }

    size_t idx = 0;
    if (!find_sensor_conn_index(txn->target.ptr, &idx)) {
        *reply_status = STATUS_ERROR;
        return;
    }
    if (g_sensor_conns[idx].pid != txn->sender_pid) {
        *reply_status = STATUS_ERROR;
        return;
    }

    /* AOSP BpSensorEventConnection sends DESTROY (code 6) without an interface token. */
    if (txn->code == 6U) {
        close_sensor_conn_at(idx);
        *send_parcel = true;
        return;
    }

    if (!pin_enforce_interface(in, DESC_SENSOR_CONN)) {
        *reply_status = STATUS_ERROR;
        return;
    }

    if (txn->code == 1U) {
        if (g_sensor_conns[idx].receive_fd < 0) {
            *reply_status = STATUS_ERROR;
            return;
        }
        if (pout_write_fd(reply, g_sensor_conns[idx].receive_fd)) {
            *send_parcel = true;
        } else {
            *reply_status = STATUS_ERROR;
        }
        return;
    }

    if (txn->code == 2U) {
        /* ENABLE_DISABLE: int32 handle, int32 enabled, int64 samplingPeriodNs,
         * int64 maxBatchReportLatencyNs, int32 reservedFlags */
        sensorfw_discover_once();
        int32_t handle = 0, enabled = 0, reserved = 0;
        int64_t sampling_ns = 50000000LL, batch_ns = 0LL;
        if (!pin_read_i32(in, &handle) || !pin_read_i32(in, &enabled)) {
            if (pout_write_i32(reply, -22)) *send_parcel = true;
            else *reply_status = STATUS_ERROR;
            return;
        }
        (void)pin_read_i64(in, &sampling_ns);
        (void)pin_read_i64(in, &batch_ns);
        (void)pin_read_i32(in, &reserved);
        int slot = find_host_sensor_slot(handle);
        if (slot < 0) {
            if (pout_write_i32(reply, -22)) *send_parcel = true;
            else *reply_status = STATUS_ERROR;
            return;
        }
        int32_t rc = 0;
        if (enabled != 0) {
            int32_t interval_ms = sfw_interval(sampling_ns);
            bool fused = vector_slot >= 0 && (slot == compass_slot || slot == vector_slot);
            bool grav_virtual = (gravity_slot >= 0 && slot == gravity_slot);
            bool started = fused
                ? (sfw_start_stream((size_t)accel_slot, interval_ms) &&
                   sfw_start_stream((size_t)compass_slot, interval_ms))
                : grav_virtual
                    ? sfw_start_stream((size_t)accel_slot, interval_ms)
                    : sfw_start_stream((size_t)slot, interval_ms);
            if (!started) {
                sensorfw_sync_active_streams();
                rc = -22;
            } else {
                g_sensor_conns[idx].enabled_mask |= (1U << (unsigned)slot);
                g_sensor_conns[idx].interval_ms[slot] = interval_ms;
                sensorfw_sync_active_streams();
                if (!fused && !grav_virtual) sfw_push_initial_onchange((size_t)slot, &g_sensor_conns[idx]);
            }
        } else {
            g_sensor_conns[idx].enabled_mask &= ~(1U << (unsigned)slot);
            sensorfw_sync_active_streams();
        }
        if (pout_write_i32(reply, rc)) *send_parcel = true;
        else *reply_status = STATUS_ERROR;
        return;
    }

    if (txn->code == 3U) {
        /* SET_EVENT_RATE: int32 handle, int64 samplingPeriodNs */
        sensorfw_discover_once();
        int32_t handle = 0;
        int64_t sampling_ns = 50000000LL;
        if (!pin_read_i32(in, &handle)) {
            if (pout_write_i32(reply, -22)) *send_parcel = true;
            else *reply_status = STATUS_ERROR;
            return;
        }
        (void)pin_read_i64(in, &sampling_ns);
        int slot = find_host_sensor_slot(handle);
        if (slot < 0) {
            if (pout_write_i32(reply, -22)) *send_parcel = true;
            else *reply_status = STATUS_ERROR;
            return;
        }
        g_sensor_conns[idx].interval_ms[slot] = sfw_interval(sampling_ns);
        sensorfw_sync_active_streams();
        if (pout_write_i32(reply, 0)) *send_parcel = true;
        else *reply_status = STATUS_ERROR;
        return;
    }

    if (txn->code == 4U) {
        /* FLUSH_SENSOR: emit META_DATA_FLUSH_COMPLETE for each enabled sensor. */
        uint32_t mask = g_sensor_conns[idx].enabled_mask;
        if (mask == 0U) {
            if (pout_write_i32(reply, -22)) *send_parcel = true;
            else *reply_status = STATUS_ERROR;
            return;
        }
        for (size_t slot = 0; slot < g_host_sensor_count; slot++) {
            if ((mask & (1U << slot)) == 0U) continue;
            struct sd_asensor_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.version = (int32_t)sizeof(ev);
            ev.sensor = 0;
            ev.type = 0; /* SENSOR_TYPE_META_DATA */
            ev.timestamp = now_boottime_ns();
            ev.u.meta.what = 0; /* META_DATA_FLUSH_COMPLETE */
            ev.u.meta.sensor = g_host_sensors[slot].handle;
            sfw_emit_to_conn(&g_sensor_conns[idx], &ev);
        }
        if (pout_write_i32(reply, 0)) *send_parcel = true;
        else *reply_status = STATUS_ERROR;
        return;
    }

    /* Code 5 (CONFIGURE_BUFFER) unsupported: return -22 (-EINVAL). */
    if (pout_write_i32(reply, -22)) {
        *send_parcel = true;
    } else {
        *reply_status = STATUS_ERROR;
    }
}

static void close_unclaimed_transaction_fds(const struct parcel_in *in) {
    if (!in->data || !in->offsets || in->offsets_count == 0U) {
        return;
    }
    for (size_t i = 0; i < in->offsets_count; i++) {
        size_t off = (size_t)in->offsets[i];
        if (off > in->size || in->size - off < sizeof(struct binder_fd_object)) {
            continue;
        }
        struct binder_fd_object fd_obj;
        memcpy(&fd_obj, in->data + off, sizeof(fd_obj));
        if (fd_obj.hdr.type == BINDER_TYPE_FD) {
            int received_fd = (int)fd_obj.fd;
            if (received_fd >= 0 && received_fd != g_binder_fd &&
                received_fd != g_epoll_fd && received_fd != g_ctrl_listen_fd) {
                close(received_fd);
            }
        }
    }
}

static void handle_transaction(const struct binder_transaction_data *txn) {
    size_t valid_offsets = 0U;
    if (txn->data.ptr.buffer != 0U && txn->data.ptr.offsets != 0U &&
        (txn->offsets_size % sizeof(binder_size_t)) == 0U &&
        (txn->offsets_size / sizeof(binder_size_t)) <=
            (txn->data_size / sizeof(struct binder_object_header))) {
        valid_offsets = (size_t)(txn->offsets_size / sizeof(binder_size_t));
    }
    struct parcel_in in = {
        .data = (const uint8_t *)(uintptr_t)txn->data.ptr.buffer,
        .size = txn->data.ptr.buffer != 0U ? (size_t)txn->data_size : 0U,
        .pos = 0,
        .offsets = valid_offsets > 0U
                       ? (const binder_size_t *)(uintptr_t)txn->data.ptr.offsets
                       : NULL,
        .offsets_count = valid_offsets,
    };

    struct bc_buf bc;
    bc_reset(&bc);
    pout_reset(&g_reply_parcel);

    bool send_parcel = false;
    int32_t reply_status = STATUS_ERROR;

    if (txn->target.ptr == NODE_CONTEXT_MGR) {
        handle_service_manager(txn, &in, &bc, &g_reply_parcel, &send_parcel,
                               &reply_status);
    } else if (txn->target.ptr == NODE_SENSOR_SERVER) {
        handle_sensor_server(txn, &in, &g_reply_parcel, &send_parcel,
                             &reply_status);
    } else if (txn->target.ptr >= NODE_SENSOR_CONN_BASE) {
        handle_sensor_conn(txn, &in, &g_reply_parcel, &send_parcel,
                           &reply_status);
    } else {
        reply_status = STATUS_UNKNOWN_TRANSACTION;
    }

    close_unclaimed_transaction_fds(&in);

    /* Always emit BC_FREE_BUFFER for every received BR_TRANSACTION. */
    bc_emit_free_buffer(&bc, txn->data.ptr.buffer);

    if (!(txn->flags & TF_ONE_WAY)) {
        if (send_parcel) {
            bc_emit_reply_parcel(&bc, &g_reply_parcel);
        } else {
            bc_emit_reply_status(&bc, reply_status);
        }
    }

    (void)bc_flush(&bc);
}

static void handle_dead_binder(binder_uintptr_t cookie) {
    struct bc_buf bc;
    bc_reset(&bc);

    bool found = false;
    uint32_t handle = 0;
    pid_t dead_pids[64];
    size_t dead_pid_count = 0;

    size_t i = g_service_count;
    while (i > 0U) {
        i--;
        if (g_services[i].death_cookie == cookie) {
            handle = g_services[i].handle;
            if (g_services[i].is_process) {
                pid_t pid = g_services[i].pid;
                bool seen = false;
                for (size_t j = 0; j < dead_pid_count; j++) {
                    if (dead_pids[j] == pid) {
                        seen = true;
                        break;
                    }
                }
                if (!seen &&
                    dead_pid_count < (sizeof(dead_pids) / sizeof(dead_pids[0]))) {
                    dead_pids[dead_pid_count++] = pid;
                }
            }
            if (i + 1U < g_service_count) {
                g_services[i] = g_services[g_service_count - 1U];
            }
            g_service_count--;
            found = true;
        }
    }

    if (found) {
        for (size_t j = 0; j < dead_pid_count; j++) {
            if (!pid_has_process_endpoint(dead_pids[j])) {
                close_sensor_conns_for_pid(dead_pids[j]);
            }
        }
    }

    (void)bc_append_cmd(&bc, BC_DEAD_BINDER_DONE, &cookie, sizeof(cookie));
    if (found) {
        (void)bc_append_cmd(&bc, BC_RELEASE, &handle, sizeof(handle));
        (void)bc_append_cmd(&bc, BC_DECREFS, &handle, sizeof(handle));
    }
    (void)bc_flush(&bc);
}

static void process_binder_events(void) {
    uint8_t readbuf[MAX_BR_BUF_BYTES];

    for (;;) {
        struct pollfd pfd = {
            .fd = g_binder_fd,
            .events = POLLIN,
            .revents = 0,
        };
        int pr = poll(&pfd, 1, 0);
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        if (pr <= 0) {
            return;
        }

        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.read_size = sizeof(readbuf);
        bwr.read_buffer = (binder_uintptr_t)(uintptr_t)readbuf;

        int rc = ioctl(g_binder_fd, BINDER_WRITE_READ, &bwr);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            if (errno == ECONNREFUSED) {
                g_should_exit = 1;
                return;
            }
            fprintf(stderr, "SDBINDER=ioctl_read_failed|errno=%d\n", errno);
            return;
        }

        if (bwr.read_consumed == 0) {
            return;
        }

        size_t pos = 0;
        size_t end = (size_t)bwr.read_consumed;
        while (pos + 4U <= end) {
            uint32_t cmd = 0;
            memcpy(&cmd, readbuf + pos, 4U);
            pos += 4U;

            switch (cmd) {
            case BR_NOOP:
            case BR_OK:
            case BR_TRANSACTION_COMPLETE:
            case BR_DEAD_REPLY:
            case BR_FAILED_REPLY:
            case BR_FROZEN_REPLY:
            case BR_SPAWN_LOOPER:
            case BR_FINISHED:
            case BR_ONEWAY_SPAM_SUSPECT:
            case BR_TRANSACTION_PENDING_FROZEN:
                break;

            case BR_ERROR:
            case BR_ACQUIRE_RESULT: {
                if (end - pos < 4U) {
                    return;
                }
                pos += 4U;
                break;
            }

            case BR_INCREFS:
            case BR_ACQUIRE: {
                if (end - pos < sizeof(struct binder_ptr_cookie)) {
                    return;
                }
                struct binder_ptr_cookie pc;
                memcpy(&pc, readbuf + pos, sizeof(pc));
                pos += sizeof(pc);
                struct bc_buf bc;
                bc_reset(&bc);
                (void)bc_append_cmd(&bc,
                                    cmd == BR_INCREFS ? BC_INCREFS_DONE
                                                      : BC_ACQUIRE_DONE,
                                    &pc, sizeof(pc));
                (void)bc_flush(&bc);
                break;
            }

            case BR_RELEASE:
            case BR_DECREFS: {
                if (end - pos < sizeof(struct binder_ptr_cookie)) {
                    return;
                }
                pos += sizeof(struct binder_ptr_cookie);
                break;
            }

            case BR_ATTEMPT_ACQUIRE: {
                if (end - pos < sizeof(struct binder_pri_ptr_cookie)) {
                    return;
                }
                pos += sizeof(struct binder_pri_ptr_cookie);
                break;
            }

            case BR_TRANSACTION: {
                if (end - pos < sizeof(struct binder_transaction_data)) {
                    return;
                }
                struct binder_transaction_data txn;
                memcpy(&txn, readbuf + pos, sizeof(txn));
                pos += sizeof(txn);
                handle_transaction(&txn);
                break;
            }

            case BR_TRANSACTION_SEC_CTX: {
                if (end - pos < sizeof(struct binder_transaction_data_secctx)) {
                    return;
                }
                struct binder_transaction_data_secctx sec;
                memcpy(&sec, readbuf + pos, sizeof(sec));
                pos += sizeof(sec);
                handle_transaction(&sec.transaction_data);
                break;
            }

            case BR_REPLY: {
                if (end - pos < sizeof(struct binder_transaction_data)) {
                    return;
                }
                struct binder_transaction_data txn;
                memcpy(&txn, readbuf + pos, sizeof(txn));
                pos += sizeof(txn);
                struct bc_buf bc;
                bc_reset(&bc);
                bc_emit_free_buffer(&bc, txn.data.ptr.buffer);
                (void)bc_flush(&bc);
                break;
            }

            case BR_DEAD_BINDER: {
                if (end - pos < sizeof(binder_uintptr_t)) {
                    return;
                }
                binder_uintptr_t cookie = 0;
                memcpy(&cookie, readbuf + pos, sizeof(cookie));
                pos += sizeof(cookie);
                handle_dead_binder(cookie);
                break;
            }

            case BR_CLEAR_DEATH_NOTIFICATION_DONE: {
                if (end - pos < sizeof(binder_uintptr_t)) {
                    return;
                }
                pos += sizeof(binder_uintptr_t);
                break;
            }

            default:
                fprintf(stderr, "SDBINDER=unknown_br|cmd=0x%08x\n", cmd);
                return;
            }
        }
    }
}

/* -------------------- Control Socket -------------------- */

static void close_ctrl_client(int slot) {
    if (slot < 0 || slot >= MAX_CTRL_CLIENTS) {
        return;
    }
    if (g_ctrl_clients[slot].fd >= 0) {
        epoll_ctl(g_epoll_fd, EPOLL_CTL_DEL, g_ctrl_clients[slot].fd, NULL);
        close(g_ctrl_clients[slot].fd);
        g_ctrl_clients[slot].fd = -1;
        g_ctrl_clients[slot].used = 0;
    }
}

static void accept_ctrl_clients(void) {
    for (;;) {
        int client = accept4(g_ctrl_listen_fd, NULL, NULL,
                             SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            return;
        }

        struct ucred cred;
        socklen_t cred_len = sizeof(cred);
        if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) < 0 ||
            cred.uid != g_my_uid) {
            close(client);
            continue;
        }

        int slot = -1;
        for (int i = 0; i < MAX_CTRL_CLIENTS; i++) {
            if (g_ctrl_clients[i].fd < 0) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            close(client);
            continue;
        }

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = EPOLL_TAG_CTRL_CLIENT_BASE + (uint64_t)slot;
        if (epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, client, &ev) < 0) {
            close(client);
            continue;
        }
        g_ctrl_clients[slot].fd = client;
        g_ctrl_clients[slot].used = 0;
    }
}

static void send_all_nonblock(int fd, const char *msg) {
    size_t len = strlen(msg);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, msg + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        sent += (size_t)n;
    }
}

static void handle_ctrl_client(int slot) {
    struct ctrl_client *c = &g_ctrl_clients[slot];
    if (c->fd < 0) {
        return;
    }

    for (;;) {
        size_t avail = sizeof(c->buf) - 1U - c->used;
        if (avail == 0U) {
            send_all_nonblock(c->fd, "invalid\n");
            close_ctrl_client(slot);
            return;
        }
        ssize_t n = read(c->fd, c->buf + c->used, avail);
        /* Always test EOF (n == 0) before EAGAIN on sockets. */
        if (n == 0) {
            close_ctrl_client(slot);
            return;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            close_ctrl_client(slot);
            return;
        }
        c->used += (size_t)n;
        c->buf[c->used] = '\0';

        if (memchr(c->buf, '\n', c->used) != NULL) {
            const char *reply = "invalid\n";
            if (strcmp(c->buf, "activate\n") == 0) {
                reply = "requested\n";
            } else if (strcmp(c->buf, "close\n") == 0) {
                reply = "closing\n";
                g_should_exit = 1;
            } else if (strcmp(c->buf, "dump\n") == 0) {
                fprintf(stderr,
                        "SDBINDER=dump|services=%zu|sensor_conns=%zu|pid=%d\n",
                        g_service_count, g_sensor_conn_count, (int)g_my_pid);
                reply = "requested\n";
            }
            send_all_nonblock(c->fd, reply);
            close_ctrl_client(slot);
            return;
        }
    }
}

static bool setup_control_socket(const char *path) {
    if (!path || !path[0]) {
        return true;
    }
    if (strlen(path) >= sizeof(g_ctrl_socket_path)) {
        fprintf(stderr, "SDBINDER=control_socket_path_too_long\n");
        return false;
    }
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != g_my_uid) {
            fprintf(stderr, "SDBINDER=control_socket_untrusted\n");
            return false;
        }
        if (unlink(path) < 0) {
            fprintf(stderr, "SDBINDER=control_socket_unlink_failed|errno=%d\n",
                    errno);
            return false;
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "SDBINDER=control_socket_create_failed|errno=%d\n",
                errno);
        return false;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        chmod(path, 0600) < 0 ||
        listen(fd, 16) < 0) {
        fprintf(stderr, "SDBINDER=control_socket_bind_failed|errno=%d\n",
                errno);
        close(fd);
        unlink(path);
        return false;
    }

    snprintf(g_ctrl_socket_path, sizeof(g_ctrl_socket_path), "%s", path);
    g_ctrl_listen_fd = fd;
    return true;
}

static bool write_ready_file(const char *path) {
    if (!path || !path[0]) {
        return true;
    }
    char tmp_path[512];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d",
                     path, (int)g_my_pid);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
        return false;
    }
    int fd = open(tmp_path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                  0600);
    if (fd < 0) {
        return false;
    }
    char pid_text[32];
    int pid_len = snprintf(pid_text, sizeof(pid_text), "%d", (int)g_my_pid);
    if (pid_len <= 0) {
        close(fd);
        unlink(tmp_path);
        return false;
    }
    size_t written = 0;
    while (written < (size_t)pid_len) {
        ssize_t k = write(fd, pid_text + written, (size_t)pid_len - written);
        if (k < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlink(tmp_path);
            return false;
        }
        written += (size_t)k;
    }
    close(fd);
    if (rename(tmp_path, path) < 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
}

/* -------------------- Initialization & Main Loop -------------------- */

static bool open_binder_device(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISCHR(st.st_mode) ||
        st.st_uid != g_my_uid || (st.st_mode & 077) != 0) {
        fprintf(stderr, "SDBINDER=device_invalid|path=%s\n", path);
        return false;
    }

    int fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) {
        fprintf(stderr, "SDBINDER=device_open_failed|errno=%d\n", errno);
        return false;
    }
    if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode) ||
        st.st_uid != g_my_uid || (st.st_mode & 077) != 0) {
        fprintf(stderr, "SDBINDER=device_fstat_invalid|path=%s\n", path);
        close(fd);
        return false;
    }

    struct binder_version vers;
    memset(&vers, 0, sizeof(vers));
    if (ioctl(fd, BINDER_VERSION, &vers) < 0 ||
        vers.protocol_version != BINDER_CURRENT_PROTOCOL_VERSION) {
        fprintf(stderr, "SDBINDER=protocol_mismatch|version=%d|expected=%d\n",
                vers.protocol_version, BINDER_CURRENT_PROTOCOL_VERSION);
        close(fd);
        return false;
    }

    void *map = mmap(NULL, BINDER_MMAP_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        fprintf(stderr, "SDBINDER=mmap_failed|errno=%d\n", errno);
        close(fd);
        return false;
    }

    fprintf(stderr, "SDBINDER=driver_configured|protocol=%d|pid=%d\n",
            vers.protocol_version, (int)g_my_pid);

    if (ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) < 0) {
        fprintf(stderr, "SDBINDER=context_manager_failed|errno=%d\n", errno);
        munmap(map, BINDER_MMAP_SIZE);
        close(fd);
        return false;
    }

    fprintf(stderr, "SDBINDER=context_manager|pid=%d\n", (int)g_my_pid);

    g_binder_fd = fd;
    g_binder_map = map;

    struct bc_buf bc;
    bc_reset(&bc);
    (void)bc_append_cmd(&bc, BC_ENTER_LOOPER, NULL, 0);
    if (!bc_flush(&bc)) {
        munmap(g_binder_map, BINDER_MMAP_SIZE);
        g_binder_map = MAP_FAILED;
        close(g_binder_fd);
        g_binder_fd = -1;
        return false;
    }
    return true;
}

static void cleanup_all(void) {
    while (g_sensor_conn_count > 0U) {
        close_sensor_conn_at(g_sensor_conn_count - 1U);
    }
    for (size_t i = 0; i < g_host_sensor_count; i++) {
        sfw_stop_stream(i);
    }
    if (g_dbus.bus && g_dbus.conn_unref) {
        g_dbus.conn_unref(g_dbus.bus);
        g_dbus.bus = NULL;
    }
    free(g_sensor_conns);
    g_sensor_conns = NULL;
    g_sensor_conn_cap = 0;

    free(g_services);
    g_services = NULL;
    g_service_count = 0;
    g_service_cap = 0;

    for (int i = 0; i < MAX_CTRL_CLIENTS; i++) {
        close_ctrl_client(i);
    }
    if (g_ctrl_listen_fd >= 0) {
        close(g_ctrl_listen_fd);
        g_ctrl_listen_fd = -1;
    }
    if (g_ctrl_socket_path[0] != '\0') {
        unlink(g_ctrl_socket_path);
        g_ctrl_socket_path[0] = '\0';
    }
    if (g_epoll_fd >= 0) {
        close(g_epoll_fd);
        g_epoll_fd = -1;
    }
    if (g_binder_map != MAP_FAILED) {
        munmap(g_binder_map, BINDER_MMAP_SIZE);
        g_binder_map = MAP_FAILED;
    }
    if (g_binder_fd >= 0) {
        close(g_binder_fd);
        g_binder_fd = -1;
    }
}

int main(void) {
    setvbuf(stderr, NULL, _IOLBF, 0);
    g_my_uid = getuid();
    g_my_pid = getpid();

    for (int i = 0; i < MAX_CTRL_CLIENTS; i++) {
        g_ctrl_clients[i].fd = -1;
        g_ctrl_clients[i].used = 0;
    }

    signal(SIGPIPE, SIG_IGN);

    sigset_t block_set, wait_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGTERM);
    sigaddset(&block_set, SIGINT);
    sigprocmask(SIG_BLOCK, &block_set, &wait_set);
    sigdelset(&wait_set, SIGTERM);
    sigdelset(&wait_set, SIGINT);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_termination_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    const char *binder_dev = getenv("SAILDROID_BINDER_DEVICE");
    if (!binder_dev || !binder_dev[0]) {
        binder_dev = DEFAULT_BINDER_DEVICE;
    }
    if (!open_binder_device(binder_dev)) {
        cleanup_all();
        return 12;
    }

    const char *ctrl_path = getenv("SAILDROID_CONTROL_SOCKET");
    if (!setup_control_socket(ctrl_path)) {
        cleanup_all();
        return 12;
    }

    g_epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (g_epoll_fd < 0) {
        fprintf(stderr, "SDBINDER=epoll_create_failed|errno=%d\n", errno);
        cleanup_all();
        return 12;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = EPOLL_TAG_BINDER;
    if (epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_binder_fd, &ev) < 0) {
        fprintf(stderr, "SDBINDER=epoll_add_binder_failed|errno=%d\n", errno);
        cleanup_all();
        return 12;
    }

    if (g_ctrl_listen_fd >= 0) {
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = EPOLL_TAG_CTRL_LISTEN;
        if (epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_ctrl_listen_fd, &ev) < 0) {
            fprintf(stderr, "SDBINDER=epoll_add_ctrl_failed|errno=%d\n", errno);
            cleanup_all();
            return 12;
        }
    }

    const char *ready_file = getenv("SAILDROID_READY_FILE");
    if (!write_ready_file(ready_file)) {
        fprintf(stderr, "SDBINDER=ready_file_failed|errno=%d\n", errno);
        cleanup_all();
        return 12;
    }

    fprintf(stderr, "SDBINDER=registry_ready|pid=%d\n", (int)g_my_pid);

    struct epoll_event events[32];
    while (!g_should_exit) {
        int nfds = epoll_pwait(g_epoll_fd, events, 32, -1, &wait_set);
        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "SDBINDER=epoll_wait_failed|errno=%d\n", errno);
            break;
        }
        for (int i = 0; i < nfds && !g_should_exit; i++) {
            uint64_t tag = events[i].data.u64;
            if (tag == EPOLL_TAG_BINDER) {
                process_binder_events();
            } else if (tag == EPOLL_TAG_CTRL_LISTEN) {
                accept_ctrl_clients();
            } else if (tag >= EPOLL_TAG_SENSOR_BASE &&
                       tag < EPOLL_TAG_SENSOR_BASE + MAX_HOST_SENSORS) {
                handle_sensor_socket_event((size_t)(tag - EPOLL_TAG_SENSOR_BASE));
            } else if (tag >= EPOLL_TAG_CTRL_CLIENT_BASE &&
                       tag < EPOLL_TAG_SENSOR_BASE) {
                int slot = (int)(tag - EPOLL_TAG_CTRL_CLIENT_BASE);
                handle_ctrl_client(slot);
            }
        }
    }

    cleanup_all();
    return 0;
}
