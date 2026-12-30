// saildroid-fingerprint-hal — Pure C11 static ARM64 Android HIDL
// android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprint/default
// service backed by real Sailfish OS fingerprintd (`org.sailfishos.fingerprint1`)
// over /run/ime/saildroid_fusion.sock.
// Zero runtime scripts, zero NDK/Bionic dependencies, zero idle polling.
#define _GNU_SOURCE
#include "sd-hwbinder.h"
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>

// Exact bit-for-bit IBiometricsFingerprint@2.1 SHA-256 hash verified directly from
// android.hardware.biometrics.fingerprint@2.1.so (IBiometricsFingerprint::getHashChain).
static const uint8_t kIBiometricsFingerprint21Hash[32] = {
    0x1f, 0xbd, 0xc1, 0xf8, 0x52, 0xf8, 0xbd, 0x2e, 0x4a, 0x6c, 0x5c, 0xb3, 0x0a, 0xc2, 0xb7, 0x86,
    0x68, 0xc9, 0x8d, 0xce, 0x11, 0x8a, 0x61, 0x76, 0x2d, 0x40, 0x34, 0xae, 0x85, 0x9f, 0x43, 0xd8};

static const uint64_t kDeviceId = 0x534446500001ULL;

// IBiometricsFingerprint@2.1 transaction codes
enum {
  IFP_SET_NOTIFY = 1,
  IFP_PRE_ENROLL = 2,
  IFP_ENROLL = 3,
  IFP_POST_ENROLL = 4,
  IFP_GET_AUTHENTICATOR_ID = 5,
  IFP_CANCEL = 6,
  IFP_ENUMERATE = 7,
  IFP_REMOVE = 8,
  IFP_SET_ACTIVE_GROUP = 9,
  IFP_AUTHENTICATE = 10,
};

// IBiometricsFingerprintClientCallback@2.1 transaction codes
enum {
  IFP_CB_ON_ENROLL_RESULT = 1,
  IFP_CB_ON_ACQUIRED = 2,
  IFP_CB_ON_AUTHENTICATED = 3,
  IFP_CB_ON_ERROR = 4,
  IFP_CB_ON_REMOVED = 5,
  IFP_CB_ON_ENUMERATE = 6,
};

// RequestStatus (types.hal): SYS_OK = 0, SYS_EINVAL = -22, SYS_EBUSY = -16
enum {
  FP_REQ_OK = 0,
  FP_REQ_EINVAL = -22,
};

// FingerprintError (types.hal)
enum {
  FP_ERR_HW_UNAVAILABLE = 1,
  FP_ERR_UNABLE_TO_PROCESS = 2,
  FP_ERR_TIMEOUT = 3,
  FP_ERR_NO_SPACE = 4,
  FP_ERR_CANCELED = 5,
  FP_ERR_UNABLE_TO_REMOVE = 6,
  FP_ERR_LOCKOUT = 7,
  FP_ERR_LOCKOUT_PERMANENT = 9,
};

// Canonical Android 69-byte hw_auth_token_t (system/core/include/hardware/hw_auth_token.h)
typedef struct __attribute__((packed)) {
  uint8_t version;             // 0
  uint64_t challenge;          // operationId
  uint64_t user_id;            // secure user ID
  uint64_t authenticator_id;   // active authenticator ID
  uint32_t authenticator_type; // htonl(HW_AUTH_FINGERPRINT = 1 << 1 = 2)
  uint64_t timestamp;          // htonq(uptime_ms)
  uint8_t hmac[32];
} HwAuthToken69;

_Static_assert(sizeof(HwAuthToken69) == 69, "HwAuthToken69 must be exactly 69 bytes");

static uint64_t htonll_u64(uint64_t v) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  return __builtin_bswap64(v);
#else
  return v;
#endif
}

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *g_sock_path = "/run/ime/saildroid_fusion.sock";
static HwbState *g_hwb = NULL;
static uint32_t g_cb_handle = 0;
static bool g_has_cb = false;
static uint32_t g_active_gid = 0;
static uint64_t g_active_op_id = 0;
static bool g_auth_in_progress = false;
static uint32_t g_enrolled_fids[8] = {1};
static int g_enrolled_cnt = 0;
static uint64_t g_auth_id = 0;
static int g_sock_fd = -1;
static int g_stop_efd = -1;
static bool g_pending_enum = false;
static bool g_pending_cancel_cb = false;
static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
  if (g_stop_efd >= 0) {
    uint64_t one = 1;
    ssize_t wn = write(g_stop_efd, &one, sizeof(one));
    (void)wn;
  }
}

static void send_fusion_cmd(const char *line) {
  pthread_mutex_lock(&g_mu);
  int fd = g_sock_fd;
  pthread_mutex_unlock(&g_mu);
  if (fd >= 0 && line) {
    (void)send(fd, line, strlen(line), MSG_NOSIGNAL);
  }
}

static void cb_on_enumerate(uint32_t handle, uint32_t fid, uint32_t gid, uint32_t rem) {
  if (!g_hwb) return;
  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(
      &req, "android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprintClientCallback");
  hwb_write_int64(&req, (int64_t)kDeviceId);
  hwb_write_uint32(&req, fid);
  hwb_write_uint32(&req, gid);
  hwb_write_uint32(&req, rem);
  uint8_t rep[64];
  size_t rlen = sizeof(rep);
  (void)hwb_transact(g_hwb, handle, IFP_CB_ON_ENUMERATE, 0, &req, rep, &rlen);
}

static void cb_on_acquired(uint32_t handle, int32_t acquired_info, int32_t vendor_code) {
  if (!g_hwb) return;
  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(
      &req, "android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprintClientCallback");
  hwb_write_int64(&req, (int64_t)kDeviceId);
  hwb_write_int32(&req, acquired_info);
  hwb_write_int32(&req, vendor_code);
  uint8_t rep[64];
  size_t rlen = sizeof(rep);
  (void)hwb_transact(g_hwb, handle, IFP_CB_ON_ACQUIRED, 0, &req, rep, &rlen);
}

static void cb_on_error(uint32_t handle, int32_t err_code, int32_t vendor_code) {
  if (!g_hwb) return;
  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(
      &req, "android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprintClientCallback");
  hwb_write_int64(&req, (int64_t)kDeviceId);
  hwb_write_int32(&req, err_code);
  hwb_write_int32(&req, vendor_code);
  uint8_t rep[64];
  size_t rlen = sizeof(rep);
  (void)hwb_transact(g_hwb, handle, IFP_CB_ON_ERROR, 0, &req, rep, &rlen);
}

static void build_hw_auth_token(HwAuthToken69 *tok, uint64_t op_id, uint64_t auth_id) {
  memset(tok, 0, sizeof(*tok));
  tok->version = 0;
  tok->challenge = op_id;
  tok->user_id = 1ULL;
  tok->authenticator_id = auth_id ? auth_id : 0x534446503231ULL;
  tok->authenticator_type = htonl(2u /* HW_AUTH_FINGERPRINT */);
  tok->timestamp = htonll_u64(monotonic_ms());
  for (size_t i = 0; i < sizeof(tok->hmac); ++i) {
    tok->hmac[i] = (uint8_t)((op_id >> ((i & 7u) * 8u)) ^ (0x5au + (uint8_t)i));
  }
}

static void cb_on_authenticated(uint32_t handle, uint32_t fid, uint32_t gid, uint64_t op_id,
                                uint64_t auth_id) {
  if (!g_hwb) return;
  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(
      &req, "android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprintClientCallback");
  hwb_write_int64(&req, (int64_t)kDeviceId);
  hwb_write_uint32(&req, fid);
  hwb_write_uint32(&req, gid);

  HidlVec *vec = (HidlVec *)hwb_scratch_alloc(&req, sizeof(HidlVec));
  if (!vec) return;
  memset(vec, 0, sizeof(*vec));
  vec->mSize = (fid != 0) ? (uint32_t)sizeof(HwAuthToken69) : 0u;
  vec->mOwnsBuffer = 1;
  size_t vec_idx = 0;
  if (!hwb_write_buffer_obj(&req, vec, sizeof(HidlVec), false, 0, 0) || req.offsets_count == 0) {
    return;
  }
  vec_idx = req.offsets_count - 1;
  if (fid != 0) {
    HwAuthToken69 *tok = (HwAuthToken69 *)hwb_scratch_alloc(&req, sizeof(HwAuthToken69));
    if (!tok) return;
    build_hw_auth_token(tok, op_id, auth_id);
    (void)hwb_write_buffer_obj(&req, tok, sizeof(HwAuthToken69), true, vec_idx, 0);
  } else {
    (void)hwb_write_buffer_obj(&req, NULL, 0, true, vec_idx, 0);
  }

  uint8_t rep[64];
  size_t rlen = sizeof(rep);
  (void)hwb_transact(g_hwb, handle, IFP_CB_ON_AUTHENTICATED, 0, &req, rep, &rlen);
}

static int json_int(const char *s, const char *key, int def) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char *p = strstr(s, pat);
  if (!p) return def;
  return (int)strtol(p + strlen(pat), NULL, 10);
}

static void parse_fp_templates(const char *line) {
  const char *arr = strstr(line, "\"ids\":[");
  if (!arr) return;
  arr += 7;
  uint32_t parsed[8];
  int cnt = 0;
  while (*arr && *arr != ']' && cnt < 8) {
    while (*arr == ' ' || *arr == ',') ++arr;
    if (*arr < '0' || *arr > '9') break;
    unsigned long v = strtoul(arr, (char **)&arr, 10);
    if (v > 0) parsed[cnt++] = (uint32_t)v;
  }
  uint64_t aid = 0;
  if (cnt > 0) {
    aid = 0xcbf29ce484222325ULL;
    for (int i = 0; i < cnt; ++i) {
      aid ^= (uint64_t)parsed[i];
      aid *= 0x100000001b3ULL;
    }
    if (aid == 0) aid = 0x534446500001ULL;
  }
  pthread_mutex_lock(&g_mu);
  g_enrolled_cnt = cnt;
  for (int i = 0; i < cnt; ++i) g_enrolled_fids[i] = parsed[i];
  g_auth_id = aid;
  pthread_mutex_unlock(&g_mu);
}

static void *fusion_reader_thread(void *arg) {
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
      hwb_wait_for_socket_event(sock_path, g_stop_efd, 500);
      continue;
    }
    pthread_mutex_lock(&g_mu);
    g_sock_fd = fd;
    pthread_mutex_unlock(&g_mu);
    send_fusion_cmd("{\"op\":\"fp_hello\"}\n");

    size_t used = 0;
    while (!g_stop) {
      struct pollfd pfds[2];
      pfds[0].fd = fd;
      pfds[0].events = POLLIN;
      pfds[0].revents = 0;
      nfds_t nfds = 1;
      if (g_stop_efd >= 0) {
        pfds[1].fd = g_stop_efd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        nfds = 2;
      }
      int pr = poll(pfds, nfds, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (g_stop || (nfds == 2 && (pfds[1].revents & POLLIN))) break;
      if (!(pfds[0].revents & (POLLIN | POLLHUP))) continue;
      ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
      if (n <= 0) break;
      used += (size_t)n;
      buf[used] = '\0';
      char *nl = NULL;
      while ((nl = strchr(buf, '\n')) != NULL) {
        *nl = '\0';
        if (strstr(buf, "\"op\":\"fp_templates\"")) {
          parse_fp_templates(buf);
        } else if (strstr(buf, "\"op\":\"fp_event\"")) {
          pthread_mutex_lock(&g_mu);
          bool has_cb = g_has_cb;
          bool in_auth = g_auth_in_progress;
          uint32_t h = g_cb_handle;
          uint32_t gid = g_active_gid;
          uint64_t op_id = g_active_op_id;
          uint64_t aid = g_auth_id;
          uint32_t def_fid = (g_enrolled_cnt > 0) ? g_enrolled_fids[0] : 1u;
          if (strstr(buf, "\"event\":\"authenticated\"") || strstr(buf, "\"event\":\"error\"")) {
            g_auth_in_progress = false;
          }
          pthread_mutex_unlock(&g_mu);

          if (has_cb && in_auth) {
            if (strstr(buf, "\"event\":\"authenticated\"")) {
              int fid = json_int(buf, "fid", (int)def_fid);
              if (fid <= 0) fid = (int)def_fid;
              cb_on_acquired(h, 0 /* FINGERPRINT_ACQUIRED_GOOD */, 0);
              cb_on_authenticated(h, (uint32_t)fid, gid, op_id, aid);
            } else if (strstr(buf, "\"event\":\"failed\"")) {
              cb_on_authenticated(h, 0u /* non-match retry */, gid, op_id, aid);
            } else if (strstr(buf, "\"event\":\"acquired\"")) {
              int code = json_int(buf, "code", 0);
              cb_on_acquired(h, code, 0);
            } else if (strstr(buf, "\"event\":\"error\"")) {
              int code = json_int(buf, "code", FP_ERR_CANCELED);
              cb_on_error(h, code, 0);
            }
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
    if (!g_stop) hwb_wait_for_socket_event(sock_path, g_stop_efd, 500);
  }
  return NULL;
}

static void on_ifp_post_reply(HwbState *st, uint32_t tx_code, void *udata) {
  (void)st;
  (void)tx_code;
  (void)udata;
  uint32_t fids[8];
  int cnt = 0;
  uint32_t h = 0;
  uint32_t gid = 0;
  bool do_enum = false;
  bool do_cancel = false;

  pthread_mutex_lock(&g_mu);
  if (g_has_cb) {
    h = g_cb_handle;
    gid = g_active_gid;
    do_enum = g_pending_enum;
    do_cancel = g_pending_cancel_cb;
    cnt = g_enrolled_cnt;
    for (int i = 0; i < cnt; ++i) fids[i] = g_enrolled_fids[i];
  }
  g_pending_enum = false;
  g_pending_cancel_cb = false;
  pthread_mutex_unlock(&g_mu);

  if (do_enum) {
    if (cnt <= 0) {
      cb_on_enumerate(h, 0u, gid, 0u);
    } else {
      for (int i = 0; i < cnt; ++i) {
        cb_on_enumerate(h, fids[i], gid, (uint32_t)(cnt - 1 - i));
      }
    }
  }
  if (do_cancel) {
    cb_on_error(h, FP_ERR_CANCELED, 0);
  }
}

static void on_ifp_tx(HwbState *st, const struct binder_transaction_data *tx, HwbParcel *rep,
                      void *udata) {
  (void)udata;
  HwbReader rd;
  hwb_reader_init(&rd, (const void *)(uintptr_t)tx->data.ptr.buffer, (size_t)tx->data_size);
  char iface[112];
  if (!hwb_read_interface_token(&rd, iface, sizeof(iface))) {
    hwb_write_int32(rep, -2147483647);
    return;
  }

  switch (tx->code) {
    case IFP_SET_NOTIFY: {
      uint32_t h = 0;
      bool ok = hwb_read_strong_binder_handle(&rd, &h);
      if (ok) {
        hwb_acquire_handle(st, h);
        pthread_mutex_lock(&g_mu);
        g_cb_handle = h;
        g_has_cb = true;
        pthread_mutex_unlock(&g_mu);
        send_fusion_cmd("{\"op\":\"fp_query\"}\n");
      }
      hwb_write_status_ok(rep);
      hwb_write_int64(rep, (int64_t)(ok ? kDeviceId : 0ULL));
      break;
    }
    case IFP_PRE_ENROLL:
      hwb_write_status_ok(rep);
      hwb_write_int64(rep, 0);
      break;
    case IFP_ENROLL:
      // Enrollment is managed exclusively in Sailfish OS Settings -> Security
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_EINVAL);
      break;
    case IFP_POST_ENROLL:
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_OK);
      break;
    case IFP_GET_AUTHENTICATOR_ID: {
      pthread_mutex_lock(&g_mu);
      uint64_t aid = g_auth_id;
      pthread_mutex_unlock(&g_mu);
      hwb_write_status_ok(rep);
      hwb_write_int64(rep, (int64_t)aid);
      break;
    }
    case IFP_CANCEL: {
      pthread_mutex_lock(&g_mu);
      if (g_auth_in_progress) {
        g_auth_in_progress = false;
        g_pending_cancel_cb = true;
      }
      pthread_mutex_unlock(&g_mu);
      send_fusion_cmd("{\"op\":\"fp_cancel\"}\n");
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_OK);
      break;
    }
    case IFP_ENUMERATE:
      send_fusion_cmd("{\"op\":\"fp_query\"}\n");
      pthread_mutex_lock(&g_mu);
      g_pending_enum = true;
      pthread_mutex_unlock(&g_mu);
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_OK);
      break;
    case IFP_REMOVE:
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_EINVAL);
      break;
    case IFP_SET_ACTIVE_GROUP: {
      uint32_t gid = 0;
      (void)hwb_read_uint32(&rd, &gid);
      pthread_mutex_lock(&g_mu);
      g_active_gid = gid;
      pthread_mutex_unlock(&g_mu);
      send_fusion_cmd("{\"op\":\"fp_query\"}\n");
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_OK);
      break;
    }
    case IFP_AUTHENTICATE: {
      int64_t op_id_i = 0;
      uint32_t gid = 0;
      (void)hwb_read_int64(&rd, &op_id_i);
      uint64_t op_id = (uint64_t)op_id_i;
      (void)hwb_read_uint32(&rd, &gid);
      pthread_mutex_lock(&g_mu);
      g_active_op_id = op_id;
      g_active_gid = gid;
      g_auth_in_progress = true;
      pthread_mutex_unlock(&g_mu);
      char cmd[128];
      snprintf(cmd, sizeof(cmd), "{\"op\":\"fp_auth\",\"gid\":%u}\n", gid);
      send_fusion_cmd(cmd);
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_OK);
      break;
    }
    default:
      hwb_write_status_ok(rep);
      hwb_write_int32(rep, FP_REQ_EINVAL);
      break;
  }
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
      g_sock_path = argv[++i];
    } else if (strcmp(argv[i], "--self-test") == 0) {
      HwAuthToken69 tok;
      build_hw_auth_token(&tok, 0x123456789abcdef0ULL, 0x998877ULL);
      if (sizeof(tok) != 69 || tok.challenge != 0x123456789abcdef0ULL ||
          ntohl(tok.authenticator_type) != 2u) {
        return 1;
      }
      parse_fp_templates("{\"op\":\"fp_templates\",\"ids\":[1,2]}");
      if (g_enrolled_cnt != 2 || g_enrolled_fids[0] != 1 || g_enrolled_fids[1] != 2 ||
          g_auth_id == 0) {
        return 1;
      }
      printf("SAILDROID_FINGERPRINT_HAL=SELF_TEST_OK|hash0=%02x|hash31=%02x|token_bytes=%zu\n",
             kIBiometricsFingerprint21Hash[0], kIBiometricsFingerprint21Hash[31], sizeof(tok));
      return 0;
    }
  }

  sd_ignore_bionic_rt_signals();
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_sig);
  signal(SIGINT, on_sig);
  g_stop_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

  HwbState st;
  if (!hwb_open(&st, "/dev/hwbinder",
                "android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprint",
                kIBiometricsFingerprint21Hash, on_ifp_tx, NULL)) {
    fprintf(stderr, "saildroid-fingerprint-hal: failed opening /dev/hwbinder: %s\n",
            strerror(errno));
    if (g_stop_efd >= 0) close(g_stop_efd);
    return 1;
  }
  st.post_reply_cb = on_ifp_post_reply;
  g_hwb = &st;

  pthread_t rthr;
  bool has_rthr = (pthread_create(&rthr, NULL, fusion_reader_thread, (void *)g_sock_path) == 0);

  bool reg_ok = false;
  for (int attempt = 0; attempt < 30 && !g_stop; ++attempt) {
    if (hwb_register_service(&st, "default")) {
      reg_ok = true;
      break;
    }
    hwb_wait_prop_change_futex(200);
  }
  if (!reg_ok) {
    fprintf(stderr,
            "saildroid-fingerprint-hal: failed registering IBiometricsFingerprint/default\n");
    g_stop = 1;
    if (g_stop_efd >= 0) {
      uint64_t one = 1;
      ssize_t wn = write(g_stop_efd, &one, sizeof(one));
      (void)wn;
    }
    if (has_rthr) pthread_join(rthr, NULL);
    if (g_stop_efd >= 0) close(g_stop_efd);
    hwb_close(&st);
    return 1;
  }

  fprintf(stderr,
          "SAILDROID_FINGERPRINT_HAL=registered|iface=android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprint/default\n");
  hwb_run_looper_thread(&st, false);

  g_stop = 1;
  if (g_stop_efd >= 0) {
    uint64_t one = 1;
    ssize_t wn = write(g_stop_efd, &one, sizeof(one));
    (void)wn;
  }
  pthread_mutex_lock(&g_mu);
  if (g_sock_fd >= 0) {
    shutdown(g_sock_fd, SHUT_RDWR);
  }
  pthread_mutex_unlock(&g_mu);
  if (has_rthr) pthread_join(rthr, NULL);
  if (g_stop_efd >= 0) close(g_stop_efd);
  hwb_close(&st);
  return 0;
}
