// saildroid-gnss-hal — Pure C11 static ARM64 Android HIDL
// android.hardware.gnss@1.0::IGnss/default service backed by real Sailfish OS
// Geoclue (Hybris Qualcomm GNSS/BeiDou/GLONASS/Galileo + Mlsdb) via
// /run/ime/saildroid_location.sock.
// Delivers genuine non-mock LocationManager.GPS_PROVIDER ("gps") fixes with
// zero idle battery drain when no app requests GPS.
#define _GNU_SOURCE
#include "sd-hwbinder.h"
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>

// Exact bit-for-bit IGnss@1.0 SHA-256 hash extracted from android.hardware.gnss@1.0.so
static const uint8_t kIGnss10Hash[32] = {
    0xed, 0xe6, 0x97, 0x10, 0xc3, 0xa9, 0x5c, 0x2c, 0xbe, 0x81, 0x8e, 0x6c, 0x8b, 0xb7, 0x2c, 0x78,
    0x16, 0x82, 0x3f, 0xac, 0xe5, 0xfc, 0x21, 0xc1, 0x77, 0x31, 0xb2, 0x6f, 0x41, 0xd9, 0x4d, 0x65};

// Exact HIDL 1.0 GnssLocation struct (64 bytes = 0x40, verified against BpHwGnssCallback)
typedef struct {
  uint16_t gnssLocationFlags;       // 0x00 (0x01=LAT_LONG,0x02=ALT,0x04=SPEED,0x08=BEARING,0x10=H_ACC)
  uint8_t _pad[6];                  // 0x02
  double latitudeDegrees;           // 0x08
  double longitudeDegrees;          // 0x10
  double altitudeMeters;            // 0x18
  float speedMetersPerSec;          // 0x20
  float bearingDegrees;             // 0x24
  float horizontalAccuracyMeters;   // 0x28
  float verticalAccuracyMeters;     // 0x2c
  float speedAccuracyMetersPerSecond;  // 0x30
  float bearingAccuracyDegrees;     // 0x34
  int64_t timestamp;                // 0x38 (UTC ms)
} HidlGnssLocation;

_Static_assert(sizeof(HidlGnssLocation) == 64, "HidlGnssLocation must be 64 bytes");

// IGnss@1.0 transaction codes
enum {
  IGNSS_SET_CALLBACK = 1,
  IGNSS_START = 2,
  IGNSS_STOP = 3,
  IGNSS_CLEANUP = 4,
  IGNSS_INJECT_TIME = 5,
  IGNSS_INJECT_LOCATION = 6,
  IGNSS_DELETE_AIDING_DATA = 7,
  IGNSS_SET_POSITION_MODE = 8,
  IGNSS_GET_EXT_FIRST = 9,
  IGNSS_GET_EXT_LAST = 18,
};

// IGnssCallback@1.0 transaction codes
enum {
  IGNSS_CB_LOCATION = 1,
  IGNSS_CB_STATUS = 2,
  IGNSS_CB_SV_STATUS = 3,
  IGNSS_CB_NMEA = 4,
  IGNSS_CB_SET_CAPABILITIES = 5,
  IGNSS_CB_ACQUIRE_WAKELOCK = 6,
  IGNSS_CB_RELEASE_WAKELOCK = 7,
  IGNSS_CB_REQUEST_TIME = 8,
  IGNSS_CB_SET_SYSTEM_INFO = 9,
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static HwbState *g_hwb = NULL;
static uint32_t g_cb_handle = 0;
static bool g_has_cb = false;
static bool g_started = false;
static int g_interval_ms = 1000;
static int g_sock_fd = -1;
static int g_stop_efd = -1;
static uint32_t g_pending_post_cb_handle = 0;
static uint8_t g_pending_post_status = 0;
static bool g_pending_post_caps = false;
static volatile sig_atomic_t g_stop = 0;

static void send_loc_cmd(const char *line) {
  pthread_mutex_lock(&g_mu);
  int fd = g_sock_fd;
  pthread_mutex_unlock(&g_mu);
  if (fd >= 0) (void)send(fd, line, strlen(line), MSG_NOSIGNAL);
}

static void cb_send_capabilities(uint32_t handle) {
  if (!g_hwb) return;
  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(&req, "android.hardware.gnss@1.0::IGnssCallback");
  hwb_write_uint32(&req, 0x01u /* SCHEDULING */);
  uint8_t rep[64];
  size_t rlen = sizeof(rep);
  (void)hwb_transact(g_hwb, handle, IGNSS_CB_SET_CAPABILITIES, 0, &req, rep, &rlen);

  // Also report IGnssCallback::GnssSystemInfo { uint16_t yearOfHw = 2023 }
  hwb_parcel_init(&req);
  hwb_write_interface_token(&req, "android.hardware.gnss@1.0::IGnssCallback");
  uint16_t *yr = (uint16_t *)hwb_scratch_alloc(&req, 2);
  if (yr) {
    *yr = 2023;
    (void)hwb_write_buffer_obj(&req, yr, 2, false, 0, 0);
    rlen = sizeof(rep);
    (void)hwb_transact(g_hwb, handle, IGNSS_CB_SET_SYSTEM_INFO, 0, &req, rep, &rlen);
  }
}

static void cb_send_status(uint32_t handle, uint8_t status_val) {
  if (!g_hwb) return;
  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(&req, "android.hardware.gnss@1.0::IGnssCallback");
  // GnssStatusValue is uint8_t written via writeUint8 (4-byte aligned in parcel)
  hwb_write_uint32(&req, (uint32_t)status_val);
  uint8_t rep[64];
  size_t rlen = sizeof(rep);
  (void)hwb_transact(g_hwb, handle, IGNSS_CB_STATUS, 0, &req, rep, &rlen);
}

static void cb_send_location(uint32_t handle, const HidlGnssLocation *loc) {
  if (!g_hwb || !loc) return;
  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(&req, "android.hardware.gnss@1.0::IGnssCallback");
  HidlGnssLocation *buf = (HidlGnssLocation *)hwb_scratch_alloc(&req, sizeof(HidlGnssLocation));
  if (!buf) return;
  *buf = *loc;
  (void)hwb_write_buffer_obj(&req, buf, sizeof(HidlGnssLocation), false, 0, 0);
  uint8_t rep[64];
  size_t rlen = sizeof(rep);
  (void)hwb_transact(g_hwb, handle, IGNSS_CB_LOCATION, 0, &req, rep, &rlen);
}

static double json_num(const char *s, const char *key, double def) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char *p = strstr(s, pat);
  if (!p) return def;
  return strtod(p + strlen(pat), NULL);
}

static bool json_bool_true(const char *s, const char *key) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":true", key);
  return strstr(s, pat) != NULL;
}

static void *loc_reader_thread(void *arg) {
  const char *sock_path = (const char *)arg;
  char buf[4096];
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
      hwb_wait_for_socket_event(sock_path, g_stop_efd, 400);
      continue;
    }
    pthread_mutex_lock(&g_mu);
    g_sock_fd = fd;
    bool was_started = g_started;
    int iv = g_interval_ms;
    pthread_mutex_unlock(&g_mu);
    if (was_started) {
      char cmd[128];
      snprintf(cmd, sizeof(cmd),
               "{\"op\":\"start\",\"role\":\"gnss\",\"fine\":true,\"allow_cached\":false,\"interval_ms\":%d}\n",
               iv);
      send_loc_cmd(cmd);
    }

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
        if (strstr(buf, "\"op\":\"fix\"")) {
          pthread_mutex_lock(&g_mu);
          bool active = g_started && g_has_cb;
          uint32_t h = g_cb_handle;
          pthread_mutex_unlock(&g_mu);
          if (active) {
            HidlGnssLocation loc;
            memset(&loc, 0, sizeof(loc));
            loc.gnssLocationFlags = 0x01u | 0x10u;  // HAS_LAT_LONG | HAS_HORIZONTAL_ACCURACY
            loc.latitudeDegrees = json_num(buf, "lat", 0.0);
            loc.longitudeDegrees = json_num(buf, "lon", 0.0);
            loc.horizontalAccuracyMeters = (float)json_num(buf, "acc", 15.0);
            if (json_bool_true(buf, "has_alt")) {
              loc.gnssLocationFlags |= 0x02u;
              loc.altitudeMeters = json_num(buf, "alt", 0.0);
            }
            if (json_bool_true(buf, "has_speed")) {
              loc.gnssLocationFlags |= 0x04u;
              loc.speedMetersPerSec = (float)json_num(buf, "speed", 0.0);
            }
            if (json_bool_true(buf, "has_bearing")) {
              loc.gnssLocationFlags |= 0x08u;
              loc.bearingDegrees = (float)json_num(buf, "bearing", 0.0);
            }
            loc.timestamp = (int64_t)json_num(buf, "time_ms", 0.0);
            cb_send_location(h, &loc);
          }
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
    if (!g_stop) hwb_wait_for_socket_event(sock_path, g_stop_efd, 400);
  }
  return NULL;
}

// Invoked synchronously by sd-hwbinder at 0.00ms right after BC_REPLY is delivered to kernel!
static void on_ignss_post_reply(HwbState *st, uint32_t tx_code, void *udata) {
  (void)st;
  (void)tx_code;
  (void)udata;
  pthread_mutex_lock(&g_mu);
  bool do_caps = g_pending_post_caps;
  uint8_t do_st = g_pending_post_status;
  uint32_t h = g_pending_post_cb_handle;
  g_pending_post_caps = false;
  g_pending_post_status = 0;
  pthread_mutex_unlock(&g_mu);

  if (do_caps) {
    cb_send_capabilities(h);
    cb_send_status(h, 3 /* ENGINE_ON */);
  } else if (do_st != 0) {
    cb_send_status(h, do_st);
  }
}

static void on_ignss_tx(HwbState *st, const struct binder_transaction_data *tx, HwbParcel *rep,
                        void *udata) {
  (void)udata;
  HwbReader rd;
  hwb_reader_init(&rd, (const void *)(uintptr_t)tx->data.ptr.buffer, (size_t)tx->data_size);
  char iface[96];
  if (!hwb_read_interface_token(&rd, iface, sizeof(iface))) {
    hwb_write_int32(rep, -2147483647);
    return;
  }

  switch (tx->code) {
    case IGNSS_SET_CALLBACK: {
      uint32_t h = 0;
      bool ok = hwb_read_strong_binder_handle(&rd, &h);
      if (ok) {
        hwb_acquire_handle(st, h);
        pthread_mutex_lock(&g_mu);
        g_cb_handle = h;
        g_has_cb = true;
        pthread_mutex_unlock(&g_mu);
      }
      hwb_write_status_ok(rep);
      hwb_write_bool(rep, ok);
      if (ok) {
        pthread_mutex_lock(&g_mu);
        g_pending_post_cb_handle = h;
        g_pending_post_caps = true;
        pthread_mutex_unlock(&g_mu);
      }
      break;
    }
    case IGNSS_START: {
      pthread_mutex_lock(&g_mu);
      g_started = true;
      int iv = g_interval_ms;
      bool has_cb = g_has_cb;
      uint32_t h = g_cb_handle;
      if (has_cb) {
        g_pending_post_cb_handle = h;
        g_pending_post_status = 1u /* SESSION_BEGIN */;
      }
      pthread_mutex_unlock(&g_mu);
      char cmd[128];
      snprintf(cmd, sizeof(cmd),
               "{\"op\":\"start\",\"role\":\"gnss\",\"fine\":true,\"allow_cached\":false,\"interval_ms\":%d}\n",
               iv);
      send_loc_cmd(cmd);
      hwb_write_status_ok(rep);
      hwb_write_bool(rep, true);
      break;
    }
    case IGNSS_STOP: {
      pthread_mutex_lock(&g_mu);
      g_started = false;
      bool has_cb = g_has_cb;
      uint32_t h = g_cb_handle;
      if (has_cb) {
        g_pending_post_cb_handle = h;
        g_pending_post_status = 2u /* SESSION_END */;
      }
      pthread_mutex_unlock(&g_mu);
      send_loc_cmd("{\"op\":\"stop\"}\n");
      hwb_write_status_ok(rep);
      hwb_write_bool(rep, true);
      break;
    }
    case IGNSS_CLEANUP:
      pthread_mutex_lock(&g_mu);
      g_started = false;
      g_has_cb = false;
      pthread_mutex_unlock(&g_mu);
      send_loc_cmd("{\"op\":\"stop\"}\n");
      hwb_write_status_ok(rep);
      break;
    case IGNSS_SET_POSITION_MODE: {
      uint32_t mode = 0, recur = 0, min_iv = 1000;
      (void)hwb_read_uint32(&rd, &mode);
      (void)hwb_read_uint32(&rd, &recur);
      (void)hwb_read_uint32(&rd, &min_iv);
      if (min_iv < 500) min_iv = 500;
      if (min_iv > 10000) min_iv = 10000;
      pthread_mutex_lock(&g_mu);
      g_interval_ms = (int)min_iv;
      pthread_mutex_unlock(&g_mu);
      hwb_write_status_ok(rep);
      hwb_write_bool(rep, true);
      break;
    }
    case IGNSS_INJECT_TIME:
    case IGNSS_INJECT_LOCATION:
      hwb_write_status_ok(rep);
      hwb_write_bool(rep, true);
      break;
    case IGNSS_DELETE_AIDING_DATA:
      hwb_write_status_ok(rep);
      break;
    default:
      // getExtension*() calls return Status::ok() + null strong binder
      if (tx->code >= IGNSS_GET_EXT_FIRST && tx->code <= IGNSS_GET_EXT_LAST) {
        hwb_write_status_ok(rep);
        hwb_write_null_binder(rep);
      } else {
        hwb_write_status_ok(rep);
      }
      break;
  }
}

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
  if (g_stop_efd >= 0) {
    uint64_t one = 1;
    ssize_t wn = write(g_stop_efd, &one, sizeof(one));
    (void)wn;
  }
}

int main(int argc, char **argv) {
  const char *sock_path = "/run/ime/saildroid_location.sock";
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) sock_path = argv[++i];
  }
  g_stop_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_sig);
  signal(SIGINT, on_sig);

  HwbState hwb;
  if (!hwb_open(&hwb, "/dev/hwbinder", "android.hardware.gnss@1.0::IGnss", kIGnss10Hash, on_ignss_tx,
                NULL)) {
    return 1;
  }
  hwb.post_reply_cb = on_ignss_post_reply;
  g_hwb = &hwb;
  if (!hwb_register_service(&hwb, "default")) {
    hwb_close(&hwb);
    return 2;
  }

  pthread_t rthr;
  pthread_create(&rthr, NULL, loc_reader_thread, (void *)sock_path);
  hwb_run_looper_thread(&hwb, false);
  hwb_close(&hwb);
  return 0;
}
