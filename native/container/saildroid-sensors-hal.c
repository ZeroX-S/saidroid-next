// saildroid-sensors-hal — Pure C11 static ARM64 Android HIDL
// android.hardware.sensors@1.0::ISensors/default service backed by real
// Sailfish OS sensorfwd (com.nokia.SensorService) via /run/ime/saildroid_sensors.sock.
// Replaces Waydroid's empty 0-sensor stub so Android apps (Amap compass/heading,
// games, camera orientation, auto-brightness) receive real hardware IMU readings
// with zero idle drain when unused or frozen.
#define _GNU_SOURCE
#include "sd-hwbinder.h"
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>

// Exact bit-for-bit ISensors@1.0 SHA-256 hash extracted from android.hardware.sensors@1.0.so
static const uint8_t kISensors10Hash[32] = {
    0xb4, 0x0c, 0x13, 0xf9, 0xa9, 0xaf, 0xfc, 0x80, 0x6c, 0x77, 0x8c, 0x1f, 0x8c, 0x78, 0xe9, 0x0d,
    0x4a, 0xcb, 0x50, 0xf1, 0xd6, 0xa6, 0xbe, 0x18, 0x5d, 0x93, 0x3d, 0x7a, 0x04, 0xb9, 0x1c, 0x5b};

// Exact HIDL 1.0 SensorInfo struct (112 bytes, verified against writeEmbeddedToParcel offsets 0x08/0x18/0x30/0x58)
typedef struct {
  int32_t sensorHandle;         // 0x00
  int32_t _pad0;                // 0x04
  HidlVec name;                 // 0x08
  HidlVec vendor;               // 0x18
  int32_t version;              // 0x28
  int32_t type;                 // 0x2c
  HidlVec typeAsString;         // 0x30
  float maxRange;               // 0x40
  float resolution;             // 0x44
  float power;                  // 0x48
  int32_t minDelay;             // 0x4c
  uint32_t fifoReservedEventCount;  // 0x50
  uint32_t fifoMaxEventCount;   // 0x54
  HidlVec requiredPermission;   // 0x58
  int32_t maxDelay;             // 0x68
  uint32_t flags;               // 0x6c
} HidlSensorInfo;

_Static_assert(sizeof(HidlSensorInfo) == 112, "HidlSensorInfo must be 112 bytes");

// Exact HIDL 1.0 Event struct (80 bytes = 0x50, verified against BpHwSensors::_hidl_injectSensorData)
typedef struct {
  int64_t timestamp;     // 0x00
  int32_t sensorHandle;  // 0x08
  int32_t sensorType;    // 0x0c
  union {
    struct {
      float x, y, z;
      int8_t status;
      uint8_t _pad[3];
    } vec3;
    struct {
      float x, y, z, w;
    } vec4;
    float scalar;
    uint64_t step_count;
    struct {
      uint32_t what;
    } meta;
    float data[16];
  } u;                   // 0x10..0x4f (64 bytes)
} HidlSensorEvent;

_Static_assert(sizeof(HidlSensorEvent) == 80, "HidlSensorEvent must be 80 bytes");

// ISensors@1.0 transaction codes
enum {
  ISENSORS_GET_SENSORS_LIST = 1,
  ISENSORS_SET_OPERATION_MODE = 2,
  ISENSORS_ACTIVATE = 3,
  ISENSORS_POLL = 4,
  ISENSORS_BATCH = 5,
  ISENSORS_FLUSH = 6,
  ISENSORS_INJECT_SENSOR_DATA = 7,
  ISENSORS_REGISTER_DIRECT_CHANNEL = 8,
  ISENSORS_UNREGISTER_DIRECT_CHANNEL = 9,
  ISENSORS_CONFIG_DIRECT_REPORT = 10,
};

#define MAX_SENSORS 20
#define EVENT_RING_CAP 256

typedef struct {
  int32_t handle;
  int32_t type;
  char name[64];
  char vendor[48];
  char type_str[64];
  float max_range;
  float resolution;
  float power;
  int32_t min_delay;
  int32_t max_delay;
  uint32_t flags;
} SensorDesc;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ev_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_list_cv = PTHREAD_COND_INITIALIZER;
static SensorDesc g_sensors[MAX_SENSORS];
static int g_sensor_count = 0;
static HidlSensorEvent g_ring[EVENT_RING_CAP];
static int g_ring_head = 0;
static int g_ring_tail = 0;
static int g_sock_fd = -1;
static int g_stop_efd = -1;
static volatile sig_atomic_t g_stop = 0;

static void push_event_locked(const HidlSensorEvent *ev) {
  int next = (g_ring_head + 1) % EVENT_RING_CAP;
  if (next == g_ring_tail) {
    g_ring_tail = (g_ring_tail + 1) % EVENT_RING_CAP;  // drop oldest if full
  }
  g_ring[g_ring_head] = *ev;
  g_ring_head = next;
  pthread_cond_signal(&g_ev_cv);
}

static void send_host_cmd(const char *json_line) {
  pthread_mutex_lock(&g_mu);
  int fd = g_sock_fd;
  pthread_mutex_unlock(&g_mu);
  if (fd < 0) return;
  size_t len = strlen(json_line);
  (void)send(fd, json_line, len, MSG_NOSIGNAL);
}

static bool json_get_str(const char *s, const char *key, char *out, size_t cap) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":\"", key);
  const char *p = strstr(s, pat);
  if (!p) return false;
  p += strlen(pat);
  size_t i = 0;
  while (*p && *p != '"' && i + 1 < cap) out[i++] = *p++;
  out[i] = '\0';
  return i > 0;
}

static double json_get_num(const char *s, const char *key, double def) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char *p = strstr(s, pat);
  if (!p) return def;
  p += strlen(pat);
  return strtod(p, NULL);
}

static uint64_t json_get_u64(const char *s, const char *key, uint64_t def) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char *p = strstr(s, pat);
  if (!p) return def;
  p += strlen(pat);
  char *ep = NULL;
  unsigned long long v = strtoull(p, &ep, 10);
  return (ep && ep != p) ? (uint64_t)v : def;
}

static void parse_sensor_list(const char *line) {
  const char *arr = strstr(line, "\"sensors\":[");
  if (!arr) return;
  arr += 11;
  SensorDesc parsed[MAX_SENSORS];
  int cnt = 0;
  const char *p = arr;
  while (cnt < MAX_SENSORS && (p = strchr(p, '{')) != NULL) {
    const char *end = strchr(p, '}');
    if (!end) break;
    size_t len = (size_t)(end - p + 1);
    char obj[512];
    if (len >= sizeof(obj)) len = sizeof(obj) - 1;
    memcpy(obj, p, len);
    obj[len] = '\0';

    SensorDesc *d = &parsed[cnt];
    memset(d, 0, sizeof(*d));
    d->handle = (int32_t)json_get_num(obj, "handle", 0);
    d->type = (int32_t)json_get_num(obj, "type", 0);
    json_get_str(obj, "name", d->name, sizeof(d->name));
    json_get_str(obj, "vendor", d->vendor, sizeof(d->vendor));
    json_get_str(obj, "type_str", d->type_str, sizeof(d->type_str));
    d->max_range = (float)json_get_num(obj, "max_range", 100.0);
    d->resolution = (float)json_get_num(obj, "resolution", 0.01);
    d->power = (float)json_get_num(obj, "power", 0.25);
    d->min_delay = (int32_t)json_get_num(obj, "min_delay", 20000);
    d->max_delay = (int32_t)json_get_num(obj, "max_delay", 1000000);
    d->flags = (uint32_t)json_get_num(obj, "flags", 0);
    if (d->handle > 0 && d->type > 0) ++cnt;
    p = end + 1;
  }
  pthread_mutex_lock(&g_mu);
  memcpy(g_sensors, parsed, (size_t)cnt * sizeof(SensorDesc));
  g_sensor_count = cnt;
  pthread_cond_broadcast(&g_list_cv);
  pthread_mutex_unlock(&g_mu);
}

static void parse_sensor_event(const char *line) {
  HidlSensorEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.sensorHandle = (int32_t)json_get_num(line, "handle", 0);
  ev.sensorType = (int32_t)json_get_num(line, "type", 0);
  ev.timestamp = (int64_t)json_get_num(line, "ts", 0);
  if (ev.timestamp <= 0) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    ev.timestamp = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
  }
  const char *vp = strstr(line, "\"v\":[");
  if (!vp || ev.sensorHandle <= 0) return;
  vp += 5;
  float vals[4] = {0, 0, 0, 0};
  int vc = 0;
  while (vc < 4 && *vp && *vp != ']') {
    char *ep = NULL;
    vals[vc] = strtof(vp, &ep);
    if (ep == vp) break;
    ++vc;
    vp = ep;
    while (*vp == ',' || *vp == ' ') ++vp;
  }
  if (ev.sensorType == 19) {
    uint64_t fallback = vals[0] >= 0.0f ? (uint64_t)vals[0] : 0ULL;
    ev.u.step_count = json_get_u64(line, "u64", fallback);
  } else if (ev.sensorType == 5 || ev.sensorType == 6 || ev.sensorType == 8 ||
             ev.sensorType == 12 || ev.sensorType == 13 || ev.sensorType == 18 ||
             ev.sensorType == 27) {
    ev.u.scalar = vals[0];
  } else if (ev.sensorType == 11) {
    ev.u.vec4.x = vals[0];
    ev.u.vec4.y = vals[1];
    ev.u.vec4.z = vals[2];
    ev.u.vec4.w = vals[3];
  } else {
    ev.u.vec3.x = vals[0];
    ev.u.vec3.y = vals[1];
    ev.u.vec3.z = vals[2];
    ev.u.vec3.status = 3;  // SENSOR_STATUS_ACCURACY_HIGH
  }
  pthread_mutex_lock(&g_mu);
  push_event_locked(&ev);
  pthread_mutex_unlock(&g_mu);
}

static void *host_reader_thread(void *arg) {
  const char *sock_path = (const char *)arg;
  char buf[8192];
  while (!g_stop) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      hwb_wait_for_socket_event(NULL, g_stop_efd, 500);
      continue;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
      close(fd);
      hwb_wait_for_socket_event(sock_path, g_stop_efd, 300);
      continue;
    }
    pthread_mutex_lock(&g_mu);
    g_sock_fd = fd;
    pthread_mutex_unlock(&g_mu);

    size_t used = 0;
    while (!g_stop) {
      struct pollfd pfd = {fd, POLLIN, 0};
      int pr = poll(&pfd, 1, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0) continue;
      ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
      if (n <= 0) break;
      used += (size_t)n;
      buf[used] = '\0';
      char *nl = NULL;
      while ((nl = strchr(buf, '\n')) != NULL) {
        *nl = '\0';
        if (strstr(buf, "\"op\":\"list\"")) {
          parse_sensor_list(buf);
        } else if (strstr(buf, "\"op\":\"event\"")) {
          parse_sensor_event(buf);
        }
        size_t rem = used - (size_t)(nl - buf + 1);
        memmove(buf, nl + 1, rem);
        used = rem;
        buf[used] = '\0';
      }
      if (used >= sizeof(buf) - 2) used = 0;
    }
    pthread_mutex_lock(&g_mu);
    if (g_sock_fd == fd) g_sock_fd = -1;
    pthread_mutex_unlock(&g_mu);
    close(fd);
    if (!g_stop) hwb_wait_for_socket_event(sock_path, g_stop_efd, 300);
  }
  return NULL;
}

static void on_isensors_tx(HwbState *st, const struct binder_transaction_data *tx, HwbParcel *rep,
                           void *udata) {
  (void)st;
  (void)udata;
  HwbReader rd;
  hwb_reader_init(&rd, (const void *)(uintptr_t)tx->data.ptr.buffer, (size_t)tx->data_size);
  char iface[96];
  if (!hwb_read_interface_token(&rd, iface, sizeof(iface))) {
    hwb_write_int32(rep, -2147483647);
    return;
  }

  switch (tx->code) {
    case ISENSORS_GET_SENSORS_LIST: {
      hwb_write_status_ok(rep);
      pthread_mutex_lock(&g_mu);
      int n = g_sensor_count;
      SensorDesc snap[MAX_SENSORS];
      if (n > 0) memcpy(snap, g_sensors, (size_t)n * sizeof(SensorDesc));
      pthread_mutex_unlock(&g_mu);

      HidlVec *vec = (HidlVec *)hwb_scratch_alloc(rep, sizeof(HidlVec));
      HidlSensorInfo *arr =
          n > 0 ? (HidlSensorInfo *)hwb_scratch_alloc(rep, (size_t)n * sizeof(HidlSensorInfo))
                : NULL;
      if (!vec) break;
      vec->mBuffer = (uint64_t)(uintptr_t)arr;
      vec->mSize = (uint32_t)n;
      size_t v_idx = hwb_write_buffer_obj(rep, vec, sizeof(HidlVec), false, 0, 0);
      size_t e_idx =
          hwb_write_buffer_obj(rep, arr, (size_t)n * sizeof(HidlSensorInfo), true, v_idx, 0);
      for (int i = 0; i < n; ++i) {
        size_t base = (size_t)i * sizeof(HidlSensorInfo);
        arr[i].sensorHandle = snap[i].handle;
        arr[i].version = 1;
        arr[i].type = snap[i].type;
        arr[i].maxRange = snap[i].max_range;
        arr[i].resolution = snap[i].resolution;
        arr[i].power = snap[i].power;
        arr[i].minDelay = snap[i].min_delay;
        arr[i].fifoReservedEventCount = 0;
        arr[i].fifoMaxEventCount = 0;
        arr[i].maxDelay = snap[i].max_delay;
        arr[i].flags = snap[i].flags;
        hwb_write_embedded_hidl_string(rep, &arr[i].name, snap[i].name, e_idx, base + 0x08);
        hwb_write_embedded_hidl_string(rep, &arr[i].vendor, snap[i].vendor, e_idx, base + 0x18);
        hwb_write_embedded_hidl_string(rep, &arr[i].typeAsString, snap[i].type_str, e_idx,
                                       base + 0x30);
        const char *req_perm = (snap[i].type == 18 || snap[i].type == 19)
                                   ? "android.permission.ACTIVITY_RECOGNITION"
                                   : "";
        hwb_write_embedded_hidl_string(rep, &arr[i].requiredPermission, req_perm, e_idx,
                                       base + 0x58);
      }
      break;
    }
    case ISENSORS_SET_OPERATION_MODE:
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, 0);  // Result::OK
      break;
    case ISENSORS_ACTIVATE: {
      int32_t handle = 0;
      bool enabled = false;
      (void)hwb_read_int32(&rd, &handle);
      (void)hwb_read_bool(&rd, &enabled);
      char cmd[128];
      snprintf(cmd, sizeof(cmd), "{\"op\":\"activate\",\"handle\":%d,\"enabled\":%s}\n", handle,
               enabled ? "true" : "false");
      send_host_cmd(cmd);
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, 0);
      break;
    }
    case ISENSORS_BATCH: {
      int32_t handle = 0;
      int64_t period_ns = 50000000LL;
      int64_t latency_ns = 0;
      (void)hwb_read_int32(&rd, &handle);
      (void)hwb_read_int64(&rd, &period_ns);
      (void)hwb_read_int64(&rd, &latency_ns);
      int pms = (int)(period_ns / 1000000LL);
      if (pms < 25) pms = 25;
      if (pms > 1000) pms = 1000;
      char cmd[128];
      snprintf(cmd, sizeof(cmd), "{\"op\":\"batch\",\"handle\":%d,\"period_ms\":%d}\n", handle, pms);
      send_host_cmd(cmd);
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, 0);
      break;
    }
    case ISENSORS_FLUSH: {
      int32_t handle = 0;
      (void)hwb_read_int32(&rd, &handle);
      HidlSensorEvent ev;
      memset(&ev, 0, sizeof(ev));
      ev.sensorHandle = handle;
      ev.sensorType = 0;  // META_DATA
      ev.u.meta.what = 1;  // META_DATA_FLUSH_COMPLETE
      pthread_mutex_lock(&g_mu);
      push_event_locked(&ev);
      pthread_mutex_unlock(&g_mu);
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, 0);
      break;
    }
    case ISENSORS_POLL: {
      int32_t max_count = 0;
      (void)hwb_read_int32(&rd, &max_count);
      if (max_count <= 0) {
        // Per ISensors@1.0 HIDL contract (called by HidlSensorHalWrapper::connectHidlServiceV1_0
        // as poll(0) liveness probe before any sensor is enabled): return BAD_VALUE immediately.
        hwb_write_status_ok(rep);
        hwb_write_int32(rep, -22);  // Result::BAD_VALUE
        HidlVec *evec = (HidlVec *)hwb_scratch_alloc(rep, sizeof(HidlVec));
        if (evec) {
          evec->mBuffer = 0;
          evec->mSize = 0;
          size_t v1 = hwb_write_buffer_obj(rep, evec, sizeof(HidlVec), false, 0, 0);
          (void)hwb_write_buffer_obj(rep, NULL, 0, true, v1, 0);
        }
        HidlVec *dvec = (HidlVec *)hwb_scratch_alloc(rep, sizeof(HidlVec));
        if (dvec) {
          dvec->mBuffer = 0;
          dvec->mSize = 0;
          size_t v2 = hwb_write_buffer_obj(rep, dvec, sizeof(HidlVec), false, 0, 0);
          (void)hwb_write_buffer_obj(rep, NULL, 0, true, v2, 0);
        }
        break;
      }
      if (max_count > 64) max_count = 64;

      HidlSensorEvent batch[64];
      int got = 0;
      pthread_mutex_lock(&g_mu);
      while (g_ring_head == g_ring_tail && !g_stop) {
        pthread_cond_wait(&g_ev_cv, &g_mu);
      }
      while (got < max_count && g_ring_head != g_ring_tail) {
        batch[got++] = g_ring[g_ring_tail];
        g_ring_tail = (g_ring_tail + 1) % EVENT_RING_CAP;
      }
      pthread_mutex_unlock(&g_mu);

      hwb_write_status_ok(rep);
      hwb_write_int32(rep, 0);  // Result::OK
      // 1st out vec: hidl_vec<Event>
      HidlVec *evec = (HidlVec *)hwb_scratch_alloc(rep, sizeof(HidlVec));
      HidlSensorEvent *earr =
          got > 0 ? (HidlSensorEvent *)hwb_scratch_alloc(rep, (size_t)got * sizeof(HidlSensorEvent))
                  : NULL;
      if (evec) {
        if (got > 0 && earr) memcpy(earr, batch, (size_t)got * sizeof(HidlSensorEvent));
        evec->mBuffer = (uint64_t)(uintptr_t)earr;
        evec->mSize = (uint32_t)got;
        size_t v1 = hwb_write_buffer_obj(rep, evec, sizeof(HidlVec), false, 0, 0);
        (void)hwb_write_buffer_obj(rep, earr, (size_t)got * sizeof(HidlSensorEvent), true, v1, 0);
      }
      // 2nd out vec: hidl_vec<SensorInfo> dynamicSensorsAdded (empty)
      HidlVec *dvec = (HidlVec *)hwb_scratch_alloc(rep, sizeof(HidlVec));
      if (dvec) {
        dvec->mBuffer = 0;
        dvec->mSize = 0;
        size_t v2 = hwb_write_buffer_obj(rep, dvec, sizeof(HidlVec), false, 0, 0);
        (void)hwb_write_buffer_obj(rep, NULL, 0, true, v2, 0);
      }
      break;
    }
    default:
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, -38);  // Result::INVALID_OPERATION
      break;
  }
}

static void *worker_looper(void *arg) {
  hwb_run_looper_thread((HwbState *)arg, true);
  return NULL;
}

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
  if (g_stop_efd >= 0) {
    uint64_t one = 1;
    ssize_t wn = write(g_stop_efd, &one, sizeof(one));
    (void)wn;
  }
  pthread_cond_broadcast(&g_ev_cv);
  pthread_cond_broadcast(&g_list_cv);
}

int main(int argc, char **argv) {
  const char *sock_path = "/run/ime/saildroid_sensors.sock";
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) sock_path = argv[++i];
  }
  g_stop_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_sig);
  signal(SIGINT, on_sig);

  pthread_t rthr;
  pthread_create(&rthr, NULL, host_reader_thread, (void *)sock_path);

  // Event-driven condvar wait (up to 2s) for host sensor catalog before registering HIDL service
  {
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += 2;
    pthread_mutex_lock(&g_mu);
    while (g_sensor_count <= 0 && !g_stop) {
      if (pthread_cond_timedwait(&g_list_cv, &g_mu, &dl) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&g_mu);
  }

  HwbState hwb;
  if (!hwb_open(&hwb, "/dev/hwbinder", "android.hardware.sensors@1.0::ISensors", kISensors10Hash,
                on_isensors_tx, NULL)) {
    return 1;
  }
  if (!hwb_register_service(&hwb, "default")) {
    hwb_close(&hwb);
    return 2;
  }

  // Spawn 2 extra binder looper threads so blocking poll() never blocks activate()/batch()/flush()!
  pthread_t t1, t2;
  pthread_create(&t1, NULL, worker_looper, &hwb);
  pthread_create(&t2, NULL, worker_looper, &hwb);
  hwb_run_looper_thread(&hwb, false);
  hwb_close(&hwb);
  return 0;
}
