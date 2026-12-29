// saildroid-vibrator-hal — Pure C11 static ARM64 Android HIDL
// android.hardware.vibrator@1.0::IVibrator/default service backed by real
// Sailfish OS NGFD (com.nokia.NonGraphicFeedback1.Backend) linear-motor haptics
// over /run/ime/saildroid_fusion.sock. Zero runtime scripts, zero NDK deps.
#define _GNU_SOURCE
#include "sd-hwbinder.h"
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>

// Exact bit-for-bit IVibrator@1.0 SHA-256 hash verified from
// android.hardware.vibrator@1.0.so (IVibrator::getHashChain).
static const uint8_t kIVibrator10Hash[32] = {
    0x06, 0xea, 0x64, 0xcc, 0x35, 0x65, 0x77, 0x7f, 0x3b, 0x25, 0x9e, 0x40, 0x0f, 0xfa, 0x71, 0x00,
    0xd0, 0x7f, 0x38, 0x27, 0xad, 0x93, 0x57, 0xb0, 0xc5, 0xd3, 0xc6, 0x51, 0x38, 0x4e, 0x55, 0x53};

// IVibrator@1.0 transaction codes
enum {
  IVIB_ON = 1,
  IVIB_OFF = 2,
  IVIB_SUPPORTS_AMPLITUDE = 3,
  IVIB_SET_AMPLITUDE = 4,
  IVIB_PERFORM = 5,
};

// IVibrator@1.0 Status codes
enum {
  VIB_STATUS_OK = 0,
  VIB_STATUS_UNKNOWN_ERROR = 1,
  VIB_STATUS_BAD_VALUE = 2,
  VIB_STATUS_UNSUPPORTED_OPERATION = 3,
};

static const char *g_sock_path = "/run/ime/saildroid_fusion.sock";
static pthread_mutex_t g_sock_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sock_fd = -1;
static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
}

static int connect_fusion_locked(void) {
  if (g_sock_fd >= 0) return g_sock_fd;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, g_sock_path, sizeof(addr.sun_path) - 1);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  g_sock_fd = fd;
  return fd;
}

static void send_fusion_msg(const char *msg) {
  size_t len = strlen(msg);
  pthread_mutex_lock(&g_sock_mu);
  for (int attempt = 0; attempt < 2; ++attempt) {
    int fd = connect_fusion_locked();
    if (fd < 0) break;
    ssize_t n = send(fd, msg, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n == (ssize_t)len) break;
    close(g_sock_fd);
    g_sock_fd = -1;
  }
  pthread_mutex_unlock(&g_sock_mu);
}

static uint32_t effect_duration_ms(uint32_t effect, uint8_t strength) {
  uint32_t base = 20;
  switch (effect) {
    case 0: base = 20; break;  // CLICK
    case 1: base = 36; break;  // DOUBLE_CLICK
    case 2: base = 12; break;  // TICK
    case 3: base = 26; break;  // THUD
    case 4: base = 16; break;  // POP
    case 5: base = 32; break;  // HEAVY_CLICK
    default: base = 20; break;
  }
  if (strength == 0) base = (base * 75u) / 100u;       // LIGHT
  else if (strength >= 2) base = (base * 125u) / 100u; // STRONG
  if (base < 10) base = 10;
  return base;
}

static void on_vibrator_tx(HwbState *st, const struct binder_transaction_data *tx, HwbParcel *rep,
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
    case IVIB_ON: {
      uint32_t ms = 25;
      (void)hwb_read_uint32(&rd, &ms);
      if (ms > 5000) ms = 5000;
      if (ms > 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "{\"op\":\"vibra_on\",\"ms\":%u}\n", ms);
        send_fusion_msg(buf);
      }
      hwb_write_status_ok(rep);
      hwb_write_uint32(rep, VIB_STATUS_OK);
      break;
    }
    case IVIB_OFF:
      send_fusion_msg("{\"op\":\"vibra_off\"}\n");
      hwb_write_status_ok(rep);
      hwb_write_uint32(rep, VIB_STATUS_OK);
      break;
    case IVIB_SUPPORTS_AMPLITUDE:
      hwb_write_status_ok(rep);
      hwb_write_bool(rep, false);
      break;
    case IVIB_SET_AMPLITUDE:
      hwb_write_status_ok(rep);
      hwb_write_uint32(rep, VIB_STATUS_UNSUPPORTED_OPERATION);
      break;
    case IVIB_PERFORM: {
      uint32_t effect = 0;
      uint32_t raw_strength = 1;
      (void)hwb_read_uint32(&rd, &effect);
      (void)hwb_read_uint32(&rd, &raw_strength);
      uint8_t strength = (uint8_t)(raw_strength & 0xffu);
      uint32_t dur = effect_duration_ms(effect, strength);
      char buf[128];
      snprintf(buf, sizeof(buf),
               "{\"op\":\"vibra_effect\",\"effect\":%u,\"strength\":%u,\"ms\":%u}\n",
               effect, (unsigned)strength, dur);
      send_fusion_msg(buf);
      hwb_write_status_ok(rep);
      hwb_write_uint32(rep, VIB_STATUS_OK);
      hwb_write_uint32(rep, dur);
      break;
    }
    default:
      hwb_write_status_ok(rep);
      hwb_write_uint32(rep, VIB_STATUS_UNSUPPORTED_OPERATION);
      break;
  }
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
      g_sock_path = argv[++i];
    } else if (strcmp(argv[i], "--self-test") == 0) {
      if (effect_duration_ms(0, 1) != 20 || effect_duration_ms(2, 0) != 10) return 1;
      printf("SAILDROID_VIBRATOR_HAL=SELF_TEST_OK|hash0=%02x|hash31=%02x\n",
             kIVibrator10Hash[0], kIVibrator10Hash[31]);
      return 0;
    }
  }

  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_sig);
  signal(SIGINT, on_sig);

  HwbState st;
  if (!hwb_open(&st, "/dev/hwbinder", "android.hardware.vibrator@1.0::IVibrator",
                kIVibrator10Hash, on_vibrator_tx, NULL)) {
    fprintf(stderr, "saildroid-vibrator-hal: failed opening /dev/hwbinder: %s\n", strerror(errno));
    return 1;
  }

  bool reg_ok = false;
  for (int attempt = 0; attempt < 30 && !g_stop; ++attempt) {
    if (hwb_register_service(&st, "default")) {
      reg_ok = true;
      break;
    }
    hwb_wait_prop_change_futex(200);
  }
  if (!reg_ok) {
    fprintf(stderr, "saildroid-vibrator-hal: failed registering IVibrator/default\n");
    hwb_close(&st);
    return 1;
  }

  fprintf(stderr, "SAILDROID_VIBRATOR_HAL=registered|iface=android.hardware.vibrator@1.0::IVibrator/default\n");
  hwb_run_looper_thread(&st, false);

  pthread_mutex_lock(&g_sock_mu);
  if (g_sock_fd >= 0) {
    close(g_sock_fd);
    g_sock_fd = -1;
  }
  pthread_mutex_unlock(&g_sock_mu);
  hwb_close(&st);
  return 0;
}
