#ifndef SAILDROID_HWBINDER_H
#define SAILDROID_HWBINDER_H
// Minimal, bit-exact pure C11 /dev/hwbinder HIDL transport & scatter-gather
// parcel engine for static ARM64 Android 13/15 HAL services (ISensors@1.0,
// IGnss@1.0) with zero libc++/Bionic/NDK dependencies.

#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// Ignore Android Bionic internal real-time debug/profiler signals (34..40, notably
// BIONIC_SIGNAL_DEBUGGER = 35 sent by system_server Watchdog / tombstoned). Static
// glibc binaries do not install Bionic's debuggerd handler, so default termination
// would kill our HIDL HALs and cause SensorService SIGABRT -> framework crash!
// SIG_IGN drops these signals at send time inside the kernel without even returning
// EINTR to blocking ioctl()/poll() calls. Never touch glibc NPTL signals 32/33.
static inline void sd_ignore_bionic_rt_signals(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_IGN;
  sa.sa_flags = SA_RESTART;
  sigemptyset(&sa.sa_mask);
  for (int sig = 34; sig <= 40; ++sig) {
    if (sig >= SIGRTMIN && sig <= SIGRTMAX) {
      (void)sigaction(sig, &sa, NULL);
    }
#if defined(__aarch64__) && defined(SYS_rt_sigaction)
    else {
      // Linux aarch64 kernel_sigaction is 24 bytes (NO sa_restorer field on arm64).
      struct {
        void (*k_sa_handler)(int);
        unsigned long sa_flags;
        uint64_t sa_mask;
      } ksa = {SIG_IGN, SA_RESTART, 0ULL};
      _Static_assert(sizeof(ksa) == 24, "aarch64 kernel_sigaction must be 24 bytes");
      (void)syscall(SYS_rt_sigaction, sig, &ksa, NULL, (size_t)8);
    }
#endif
  }
}

#ifndef BINDER_BUFFER_FLAG_HAS_PARENT
#define BINDER_BUFFER_FLAG_HAS_PARENT 0x01
#endif

// Standard HIDL IBase system transaction codes
#define HIDL_CODE_INTERFACE_CHAIN 256067662u
#define HIDL_CODE_DEBUG 256131655u
#define HIDL_CODE_INTERFACE_DESCRIPTOR 256136003u
#define HIDL_CODE_GET_HASH_CHAIN 256398152u
#define HIDL_CODE_SET_HAL_INSTRUMENTATION 256462420u
#define HIDL_CODE_LINK_TO_DEATH 256660555u
#define HIDL_CODE_PING 256921159u
#define HIDL_CODE_GET_DEBUG_INFO 257049926u
#define HIDL_CODE_NOTIFY_SYSPROPS_CHANGED 257120595u
#define HIDL_CODE_UNLINK_TO_DEATH 257250379u

// Standard IBase@1.0 SHA-256 interface hash
static const uint8_t kHidlIBaseHash[32] = {
    0xec, 0x7f, 0xd7, 0x9e, 0xd0, 0x2d, 0xfa, 0x85, 0xbc, 0x49, 0x94, 0x26, 0xad, 0xae, 0x3e, 0xbe,
    0x23, 0xef, 0x05, 0x24, 0xf3, 0xcd, 0x69, 0x57, 0x13, 0x93, 0x24, 0xb8, 0x3b, 0x18, 0xca, 0x4c};

typedef struct __attribute__((packed)) {
  uint64_t mBuffer;
  uint32_t mSize;
  uint8_t mOwnsBuffer;
  uint8_t _pad[3];
} HidlVec;

_Static_assert(sizeof(HidlVec) == 16, "hidl_vec / hidl_string must be 16 bytes");

typedef struct {
  int32_t pid;
  uint32_t _pad0;
  uint64_t ptr;
  int32_t arch;  // 1 = IS_64BIT
  uint32_t _pad1;
} HidlDebugInfo;

_Static_assert(sizeof(HidlDebugInfo) == 24, "DebugInfo must be 24 bytes");

#define HWB_MAX_DATA 65536
#define HWB_MAX_OFFSETS 1024
#define HWB_MAX_SCRATCH 131072

typedef struct {
  uint8_t data[HWB_MAX_DATA];
  size_t data_size;
  binder_size_t offsets[HWB_MAX_OFFSETS];
  size_t offsets_count;
  uint8_t scratch[HWB_MAX_SCRATCH];
  size_t scratch_used;
  binder_size_t buffers_size;
  bool error;
} HwbParcel;

static inline size_t hwb_align4(size_t n) { return (n + 3u) & ~3u; }
static inline size_t hwb_align8(size_t n) { return (n + 7u) & ~7u; }

static inline void hwb_parcel_init(HwbParcel *p) {
  p->data_size = 0;
  p->offsets_count = 0;
  p->scratch_used = 0;
  p->buffers_size = 0;
  p->error = false;
}

static inline void *hwb_scratch_alloc(HwbParcel *p, size_t n) {
  size_t off = hwb_align8(p->scratch_used);
  if (off + n > HWB_MAX_SCRATCH) {
    p->error = true;
    return NULL;
  }
  void *ptr = p->scratch + off;
  memset(ptr, 0, n);
  p->scratch_used = off + n;
  return ptr;
}

static inline void hwb_write_raw(HwbParcel *p, const void *src, size_t len) {
  size_t padded = hwb_align4(len);
  if (p->error || p->data_size + padded > HWB_MAX_DATA) {
    p->error = true;
    return;
  }
  if (len > 0 && src) memcpy(p->data + p->data_size, src, len);
  if (padded > len) memset(p->data + p->data_size + len, 0, padded - len);
  p->data_size += padded;
}

static inline void hwb_write_int32(HwbParcel *p, int32_t v) { hwb_write_raw(p, &v, sizeof(v)); }
static inline void hwb_write_uint32(HwbParcel *p, uint32_t v) { hwb_write_raw(p, &v, sizeof(v)); }
static inline void hwb_write_int64(HwbParcel *p, int64_t v) { hwb_write_raw(p, &v, sizeof(v)); }
static inline void hwb_write_uint64(HwbParcel *p, uint64_t v) { hwb_write_raw(p, &v, sizeof(v)); }
static inline void hwb_write_bool(HwbParcel *p, bool v) {
  int32_t iv = v ? 1 : 0;
  hwb_write_int32(p, iv);
}
static inline void hwb_write_status_ok(HwbParcel *p) { hwb_write_int32(p, 0); }

static inline void hwb_write_interface_token(HwbParcel *p, const char *iface) {
  // libhwbinder Parcel::writeInterfaceToken writes NUL-terminated C string padded to 4 bytes
  hwb_write_raw(p, iface, strlen(iface) + 1);
}

static inline size_t hwb_write_buffer_obj(HwbParcel *p, const void *buf, size_t len,
                                          bool has_parent, size_t parent_idx,
                                          size_t parent_offset) {
  if (p->error || p->offsets_count >= HWB_MAX_OFFSETS ||
      p->data_size + sizeof(struct binder_buffer_object) > HWB_MAX_DATA) {
    p->error = true;
    return 0;
  }
  size_t idx = p->offsets_count;
  p->offsets[p->offsets_count++] = (binder_size_t)p->data_size;

  struct binder_buffer_object bbo;
  memset(&bbo, 0, sizeof(bbo));
  bbo.hdr.type = BINDER_TYPE_PTR;
  bbo.flags = has_parent ? BINDER_BUFFER_FLAG_HAS_PARENT : 0;
  bbo.buffer = (binder_uintptr_t)(uintptr_t)buf;
  bbo.length = (binder_size_t)len;
  bbo.parent = (binder_size_t)parent_idx;
  bbo.parent_offset = (binder_size_t)parent_offset;

  memcpy(p->data + p->data_size, &bbo, sizeof(bbo));
  p->data_size += sizeof(bbo);
  p->buffers_size += (binder_size_t)hwb_align8(len);
  return idx;
}

static inline void hwb_write_strong_binder(HwbParcel *p, uintptr_t binder_ptr, uintptr_t cookie) {
  if (p->error || p->offsets_count >= HWB_MAX_OFFSETS ||
      p->data_size + sizeof(struct flat_binder_object) > HWB_MAX_DATA) {
    p->error = true;
    return;
  }
  p->offsets[p->offsets_count++] = (binder_size_t)p->data_size;
  struct flat_binder_object obj;
  memset(&obj, 0, sizeof(obj));
  obj.hdr.type = BINDER_TYPE_BINDER;
  obj.flags = 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS;
  obj.binder = (binder_uintptr_t)binder_ptr;
  obj.cookie = (binder_uintptr_t)cookie;
  memcpy(p->data + p->data_size, &obj, sizeof(obj));
  p->data_size += sizeof(obj);
}

static inline void hwb_write_null_binder(HwbParcel *p) {
  if (p->error || p->data_size + sizeof(struct flat_binder_object) > HWB_MAX_DATA) {
    p->error = true;
    return;
  }
  // Per AOSP libhwbinder Parcel::writeStrongBinder(nullptr): a null binder is
  // serialized as a zeroed BINDER_TYPE_BINDER flat_binder_object WITHOUT adding
  // its offset to offsets[], so the kernel does not materialize a dummy handle.
  struct flat_binder_object obj;
  memset(&obj, 0, sizeof(obj));
  obj.hdr.type = BINDER_TYPE_BINDER;
  obj.flags = 0;
  obj.binder = 0;
  obj.cookie = 0;
  memcpy(p->data + p->data_size, &obj, sizeof(obj));
  p->data_size += sizeof(obj);
}

static inline size_t hwb_write_hidl_string(HwbParcel *p, const char *s) {
  if (!s) s = "";
  size_t slen = strlen(s);
  HidlVec *hdr = (HidlVec *)hwb_scratch_alloc(p, sizeof(HidlVec));
  char *copy = (char *)hwb_scratch_alloc(p, slen + 1);
  if (!hdr || !copy) return 0;
  memcpy(copy, s, slen + 1);
  hdr->mBuffer = (uint64_t)(uintptr_t)copy;
  hdr->mSize = (uint32_t)slen;
  hdr->mOwnsBuffer = 0;
  size_t parent_idx = hwb_write_buffer_obj(p, hdr, sizeof(HidlVec), false, 0, 0);
  (void)hwb_write_buffer_obj(p, copy, slen + 1, true, parent_idx, 0);
  return parent_idx;
}

static inline void hwb_write_embedded_hidl_string(HwbParcel *p, HidlVec *field_in_parent,
                                                  const char *s, size_t parent_idx,
                                                  size_t field_offset) {
  if (!s) s = "";
  size_t slen = strlen(s);
  char *copy = (char *)hwb_scratch_alloc(p, slen + 1);
  if (!copy) return;
  memcpy(copy, s, slen + 1);
  field_in_parent->mBuffer = (uint64_t)(uintptr_t)copy;
  field_in_parent->mSize = (uint32_t)slen;
  field_in_parent->mOwnsBuffer = 0;
  (void)hwb_write_buffer_obj(p, copy, slen + 1, true, parent_idx, field_offset);
}

// Reader helpers for incoming BR_TRANSACTION parcel
typedef struct {
  const uint8_t *data;
  size_t size;
  size_t pos;
} HwbReader;

static inline void hwb_reader_init(HwbReader *r, const void *data, size_t size) {
  r->data = (const uint8_t *)data;
  r->size = size;
  r->pos = 0;
}

static inline bool hwb_read_interface_token(HwbReader *r, char *out, size_t cap) {
  if (r->pos >= r->size) return false;
  const char *s = (const char *)(r->data + r->pos);
  size_t rem = r->size - r->pos;
  size_t len = strnlen(s, rem);
  if (len == rem) return false;
  if (out && cap > 0) {
    size_t cp = len < cap - 1 ? len : cap - 1;
    memcpy(out, s, cp);
    out[cp] = '\0';
  }
  r->pos += hwb_align4(len + 1);
  return true;
}

static inline bool hwb_read_int32(HwbReader *r, int32_t *out) {
  if (r->pos + 4 > r->size) return false;
  memcpy(out, r->data + r->pos, 4);
  r->pos += 4;
  return true;
}

static inline bool hwb_read_uint32(HwbReader *r, uint32_t *out) {
  if (r->pos + 4 > r->size) return false;
  memcpy(out, r->data + r->pos, 4);
  r->pos += 4;
  return true;
}

static inline bool hwb_read_int64(HwbReader *r, int64_t *out) {
  if (r->pos + 8 > r->size) return false;
  memcpy(out, r->data + r->pos, 8);
  r->pos += 8;
  return true;
}

static inline bool hwb_read_bool(HwbReader *r, bool *out) {
  int32_t v = 0;
  if (!hwb_read_int32(r, &v)) return false;
  *out = (v != 0);
  return true;
}

static inline bool hwb_read_strong_binder_handle(HwbReader *r, uint32_t *handle_out) {
  if (r->pos + sizeof(struct flat_binder_object) > r->size) return false;
  struct flat_binder_object obj;
  memcpy(&obj, r->data + r->pos, sizeof(obj));
  r->pos += sizeof(obj);
  if (obj.hdr.type != BINDER_TYPE_HANDLE) return false;
  *handle_out = obj.handle;
  return true;
}

// Runtime /dev/hwbinder connection
typedef struct HwbState HwbState;
typedef void (*HwbTxHandler)(HwbState *st, const struct binder_transaction_data *tx,
                             HwbParcel *reply, void *udata);
typedef void (*HwbPostReplyFn)(HwbState *st, uint32_t tx_code, void *udata);

struct HwbState {
  int fd;
  void *mapped;
  size_t map_size;
  const char *iface_name;
  uint8_t iface_hash[32];
  uintptr_t service_ptr;
  HwbTxHandler handler;
  HwbPostReplyFn post_reply_cb;
  void *udata;
  pthread_mutex_t io_mu;
};

// Event-driven socket wait using inotify + optional stop eventfd (zero fixed usleep delays).
static inline void hwb_wait_for_socket_event(const char *sock_path, int stop_efd, int max_wait_ms) {
  int ifd = -1;
  struct stat st;
  if (sock_path && sock_path[0] != '\0' && stat(sock_path, &st) != 0) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", sock_path);
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) {
      *sl = '\0';
      ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
      if (ifd >= 0) {
        (void)inotify_add_watch(ifd, dir, IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
        if (stat(sock_path, &st) == 0) {
          close(ifd);
          return;
        }
      }
    }
  }
  struct pollfd pfds[2];
  nfds_t nfds = 0;
  if (stop_efd >= 0) {
    pfds[nfds].fd = stop_efd;
    pfds[nfds].events = POLLIN;
    pfds[nfds].revents = 0;
    ++nfds;
  }
  if (ifd >= 0) {
    pfds[nfds].fd = ifd;
    pfds[nfds].events = POLLIN;
    pfds[nfds].revents = 0;
    ++nfds;
  }
  if (nfds > 0) {
    (void)poll(pfds, nfds, max_wait_ms);
  } else {
    struct pollfd dummy = {-1, 0, 0};
    (void)poll(&dummy, 0, max_wait_ms);
  }
  if (ifd >= 0) close(ifd);
}

// Event-driven wait on Android `/dev/__properties__/properties_serial` futex for hwservicemanager.
static inline void hwb_wait_prop_change_futex(int timeout_ms) {
  int fd = open("/dev/__properties__/properties_serial", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    struct pollfd dummy = {-1, 0, 0};
    (void)poll(&dummy, 0, timeout_ms);
    return;
  }
  void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (m == MAP_FAILED) return;
  uint32_t cur = __atomic_load_n((const uint32_t *)m, __ATOMIC_ACQUIRE);
  struct timespec fts;
  fts.tv_sec = timeout_ms / 1000;
  fts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
  (void)syscall(SYS_futex, (const uint32_t *)m, FUTEX_WAIT, cur, &fts, NULL, 0);
  munmap(m, 4096);
}

static inline bool hwb_open(HwbState *st, const char *dev_path, const char *iface_name,
                            const uint8_t iface_hash[32], HwbTxHandler handler, void *udata) {
  sd_ignore_bionic_rt_signals();
  memset(st, 0, sizeof(*st));
  st->fd = -1;
  st->iface_name = iface_name;
  memcpy(st->iface_hash, iface_hash, 32);
  st->service_ptr = (uintptr_t)st;
  st->handler = handler;
  st->udata = udata;
  pthread_mutex_init(&st->io_mu, NULL);

  st->fd = open(dev_path ? dev_path : "/dev/hwbinder", O_RDWR | O_CLOEXEC);
  if (st->fd < 0) return false;
  struct binder_version ver;
  memset(&ver, 0, sizeof(ver));
  if (ioctl(st->fd, BINDER_VERSION, &ver) != 0) {
    close(st->fd);
    st->fd = -1;
    return false;
  }
  uint32_t max_threads = 4;
  (void)ioctl(st->fd, BINDER_SET_MAX_THREADS, &max_threads);

  st->map_size = 1024 * 1024;
  st->mapped = mmap(NULL, st->map_size, PROT_READ, MAP_PRIVATE, st->fd, 0);
  if (st->mapped == MAP_FAILED) {
    st->mapped = NULL;
    close(st->fd);
    st->fd = -1;
    return false;
  }
  return true;
}

static inline void hwb_close(HwbState *st) {
  if (st->mapped) {
    munmap(st->mapped, st->map_size);
    st->mapped = NULL;
  }
  if (st->fd >= 0) {
    close(st->fd);
    st->fd = -1;
  }
  pthread_mutex_destroy(&st->io_mu);
}

static inline void hwb_free_buffer(HwbState *st, binder_uintptr_t ptr) {
  struct {
    uint32_t cmd;
    binder_uintptr_t ptr;
  } __attribute__((packed)) msg;
  msg.cmd = BC_FREE_BUFFER;
  msg.ptr = ptr;
  struct binder_write_read bwr;
  memset(&bwr, 0, sizeof(bwr));
  bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&msg;
  bwr.write_size = sizeof(msg);
  (void)ioctl(st->fd, BINDER_WRITE_READ, &bwr);
}

static inline void hwb_acquire_handle(HwbState *st, uint32_t handle) {
  struct {
    uint32_t cmd1;
    uint32_t h1;
    uint32_t cmd2;
    uint32_t h2;
  } __attribute__((packed)) msg = {BC_INCREFS, handle, BC_ACQUIRE, handle};
  struct binder_write_read bwr;
  memset(&bwr, 0, sizeof(bwr));
  bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&msg;
  bwr.write_size = sizeof(msg);
  (void)ioctl(st->fd, BINDER_WRITE_READ, &bwr);
}

static inline bool hwb_send_reply(HwbState *st, const HwbParcel *rep) {
  struct {
    uint32_t cmd;
    struct binder_transaction_data_sg tr_sg;
  } __attribute__((packed)) msg;
  memset(&msg, 0, sizeof(msg));
  msg.cmd = BC_REPLY_SG;
  msg.tr_sg.transaction_data.data_size = (binder_size_t)rep->data_size;
  msg.tr_sg.transaction_data.offsets_size =
      (binder_size_t)(rep->offsets_count * sizeof(binder_size_t));
  msg.tr_sg.transaction_data.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)rep->data;
  msg.tr_sg.transaction_data.data.ptr.offsets = (binder_uintptr_t)(uintptr_t)rep->offsets;
  msg.tr_sg.buffers_size = rep->buffers_size;

  struct binder_write_read bwr;
  memset(&bwr, 0, sizeof(bwr));
  bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&msg;
  bwr.write_size = sizeof(msg);
  return ioctl(st->fd, BINDER_WRITE_READ, &bwr) == 0;
}

static inline bool hwb_handle_ibase(HwbState *st, uint32_t code, HwbParcel *rep) {
  switch (code) {
    case HIDL_CODE_INTERFACE_CHAIN: {
      hwb_write_status_ok(rep);
      HidlVec *vec = (HidlVec *)hwb_scratch_alloc(rep, sizeof(HidlVec));
      HidlVec *elems = (HidlVec *)hwb_scratch_alloc(rep, 2 * sizeof(HidlVec));
      if (!vec || !elems) return true;
      vec->mBuffer = (uint64_t)(uintptr_t)elems;
      vec->mSize = 2;
      size_t v_idx = hwb_write_buffer_obj(rep, vec, sizeof(HidlVec), false, 0, 0);
      size_t e_idx = hwb_write_buffer_obj(rep, elems, 2 * sizeof(HidlVec), true, v_idx, 0);
      hwb_write_embedded_hidl_string(rep, &elems[0], st->iface_name, e_idx, 0);
      hwb_write_embedded_hidl_string(rep, &elems[1], "android.hidl.base@1.0::IBase", e_idx,
                                     sizeof(HidlVec));
      return true;
    }
    case HIDL_CODE_INTERFACE_DESCRIPTOR: {
      hwb_write_status_ok(rep);
      hwb_write_hidl_string(rep, st->iface_name);
      return true;
    }
    case HIDL_CODE_GET_HASH_CHAIN: {
      hwb_write_status_ok(rep);
      HidlVec *vec = (HidlVec *)hwb_scratch_alloc(rep, sizeof(HidlVec));
      uint8_t *hashes = (uint8_t *)hwb_scratch_alloc(rep, 64);
      if (!vec || !hashes) return true;
      memcpy(hashes, st->iface_hash, 32);
      memcpy(hashes + 32, kHidlIBaseHash, 32);
      vec->mBuffer = (uint64_t)(uintptr_t)hashes;
      vec->mSize = 2;
      size_t v_idx = hwb_write_buffer_obj(rep, vec, sizeof(HidlVec), false, 0, 0);
      (void)hwb_write_buffer_obj(rep, hashes, 64, true, v_idx, 0);
      return true;
    }
    case HIDL_CODE_GET_DEBUG_INFO: {
      hwb_write_status_ok(rep);
      HidlDebugInfo *di = (HidlDebugInfo *)hwb_scratch_alloc(rep, sizeof(HidlDebugInfo));
      if (!di) return true;
      di->pid = (int32_t)getpid();
      di->ptr = (uint64_t)st->service_ptr;
      di->arch = 1;  // IS_64BIT
      (void)hwb_write_buffer_obj(rep, di, sizeof(HidlDebugInfo), false, 0, 0);
      return true;
    }
    case HIDL_CODE_DEBUG:
    case HIDL_CODE_SET_HAL_INSTRUMENTATION:
    case HIDL_CODE_LINK_TO_DEATH:
    case HIDL_CODE_PING:
    case HIDL_CODE_NOTIFY_SYSPROPS_CHANGED:
    case HIDL_CODE_UNLINK_TO_DEATH:
      hwb_write_status_ok(rep);
      return true;
    default:
      return false;
  }
}

static inline void hwb_dispatch_tx(HwbState *st, const struct binder_transaction_data *tx) {
  HwbParcel rep;
  hwb_parcel_init(&rep);
  if (!hwb_handle_ibase(st, tx->code, &rep)) {
    if (st->handler) {
      st->handler(st, tx, &rep, st->udata);
    } else {
      hwb_write_status_ok(&rep);
    }
  }
  if (!(tx->flags & TF_ONE_WAY)) {
    (void)hwb_send_reply(st, &rep);
  }
  uint32_t tx_code = tx->code;
  hwb_free_buffer(st, tx->data.ptr.buffer);
  if (st->post_reply_cb) {
    st->post_reply_cb(st, tx_code, st->udata);
  }
}

// Parse a binder read buffer, dispatching any nested incoming BR_TRANSACTIONs
// and returning true if BR_REPLY was received (with reply bytes copied out).
static inline int hwb_process_readbuf(HwbState *st, const uint8_t *buf, size_t consumed,
                                      uint8_t *reply_out, size_t *reply_len_io) {
  size_t off = 0;
  int got_reply = 0;
  while (off + 4 <= consumed) {
    uint32_t cmd = 0;
    memcpy(&cmd, buf + off, 4);
    off += 4;
    switch (cmd) {
      case BR_NOOP:
      case BR_TRANSACTION_COMPLETE:
      case BR_SPAWN_LOOPER:
        break;
      case BR_INCREFS:
      case BR_ACQUIRE:
      case BR_RELEASE:
      case BR_DECREFS:
        if (off + sizeof(struct binder_ptr_cookie) <= consumed) {
          struct binder_ptr_cookie pc;
          memcpy(&pc, buf + off, sizeof(pc));
          off += sizeof(pc);
          if (cmd == BR_INCREFS || cmd == BR_ACQUIRE) {
            struct {
              uint32_t cmd;
              struct binder_ptr_cookie pc;
            } __attribute__((packed)) ack = {
                (cmd == BR_INCREFS) ? BC_INCREFS_DONE : BC_ACQUIRE_DONE, pc};
            struct binder_write_read bwr;
            memset(&bwr, 0, sizeof(bwr));
            bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&ack;
            bwr.write_size = sizeof(ack);
            (void)ioctl(st->fd, BINDER_WRITE_READ, &bwr);
          }
        }
        break;
      case BR_TRANSACTION: {
        if (off + sizeof(struct binder_transaction_data) <= consumed) {
          struct binder_transaction_data tx;
          memcpy(&tx, buf + off, sizeof(tx));
          off += sizeof(tx);
          hwb_dispatch_tx(st, &tx);
        }
        break;
      }
      case BR_REPLY: {
        if (off + sizeof(struct binder_transaction_data) <= consumed) {
          struct binder_transaction_data tx;
          memcpy(&tx, buf + off, sizeof(tx));
          off += sizeof(tx);
          if (reply_out && reply_len_io) {
            size_t cp = (size_t)tx.data_size;
            if (cp > *reply_len_io) cp = *reply_len_io;
            if (cp > 0 && tx.data.ptr.buffer) {
              memcpy(reply_out, (const void *)(uintptr_t)tx.data.ptr.buffer, cp);
            }
            *reply_len_io = cp;
          }
          hwb_free_buffer(st, tx.data.ptr.buffer);
          got_reply = 1;
        }
        break;
      }
      case BR_DEAD_REPLY:
      case BR_FAILED_REPLY:
        got_reply = -1;
        break;
      case BR_ERROR:
        if (off + 4 <= consumed) off += 4;
        break;
      case BR_DEAD_BINDER:
      case BR_CLEAR_DEATH_NOTIFICATION_DONE:
        if (off + sizeof(binder_uintptr_t) <= consumed) off += sizeof(binder_uintptr_t);
        break;
      default:
        return got_reply;
    }
  }
  return got_reply;
}

static inline bool hwb_transact(HwbState *st, uint32_t handle, uint32_t code, uint32_t flags,
                                const HwbParcel *req, uint8_t *reply_out, size_t *reply_len_io) {
  struct {
    uint32_t cmd;
    struct binder_transaction_data_sg tr_sg;
  } __attribute__((packed)) msg;
  memset(&msg, 0, sizeof(msg));
  msg.cmd = BC_TRANSACTION_SG;
  msg.tr_sg.transaction_data.target.handle = handle;
  msg.tr_sg.transaction_data.code = code;
  msg.tr_sg.transaction_data.flags = flags;
  msg.tr_sg.transaction_data.data_size = (binder_size_t)req->data_size;
  msg.tr_sg.transaction_data.offsets_size =
      (binder_size_t)(req->offsets_count * sizeof(binder_size_t));
  msg.tr_sg.transaction_data.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)req->data;
  msg.tr_sg.transaction_data.data.ptr.offsets = (binder_uintptr_t)(uintptr_t)req->offsets;
  msg.tr_sg.buffers_size = req->buffers_size;

  uint8_t rbuf[4096];
  struct binder_write_read bwr;
  memset(&bwr, 0, sizeof(bwr));
  bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&msg;
  bwr.write_size = sizeof(msg);
  bwr.read_buffer = (binder_uintptr_t)(uintptr_t)rbuf;
  bwr.read_size = sizeof(rbuf);

  int rc = 0;
  do {
    rc = ioctl(st->fd, BINDER_WRITE_READ, &bwr);
  } while (rc < 0 && errno == EINTR);
  if (rc != 0) return false;
  int r = hwb_process_readbuf(st, rbuf, (size_t)bwr.read_consumed, reply_out, reply_len_io);
  if (flags & TF_ONE_WAY) return r >= 0;

  while (r == 0) {
    memset(&bwr, 0, sizeof(bwr));
    bwr.read_buffer = (binder_uintptr_t)(uintptr_t)rbuf;
    bwr.read_size = sizeof(rbuf);
    if (ioctl(st->fd, BINDER_WRITE_READ, &bwr) != 0) {
      if (errno == EINTR) continue;
      return false;
    }
    r = hwb_process_readbuf(st, rbuf, (size_t)bwr.read_consumed, reply_out, reply_len_io);
  }
  return r > 0;
}

static inline bool hwb_register_service(HwbState *st, const char *instance_name) {
  // Enter looper first so hwservicemanager's interfaceChain callback succeeds cleanly!
  uint32_t enter = BC_ENTER_LOOPER;
  struct binder_write_read bwr;
  memset(&bwr, 0, sizeof(bwr));
  bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&enter;
  bwr.write_size = sizeof(enter);
  (void)ioctl(st->fd, BINDER_WRITE_READ, &bwr);

  HwbParcel req;
  hwb_parcel_init(&req);
  hwb_write_interface_token(&req, "android.hidl.manager@1.0::IServiceManager");
  hwb_write_hidl_string(&req, instance_name ? instance_name : "default");
  hwb_write_strong_binder(&req, st->service_ptr, 0);

  uint8_t rep[256];
  size_t rlen = sizeof(rep);
  if (!hwb_transact(st, 0, 2 /* IServiceManager::add */, 0, &req, rep, &rlen)) return false;
  if (rlen >= 8) {
    int32_t st_code = -1, ok = 0;
    memcpy(&st_code, rep, 4);
    memcpy(&ok, rep + 4, 4);
    return st_code == 0 && ok != 0;
  }
  return true;
}

static inline void hwb_run_looper_thread(HwbState *st, bool register_thread) {
  if (register_thread) {
    uint32_t cmd = BC_REGISTER_LOOPER;
    struct binder_write_read bwr;
    memset(&bwr, 0, sizeof(bwr));
    bwr.write_buffer = (binder_uintptr_t)(uintptr_t)&cmd;
    bwr.write_size = sizeof(cmd);
    (void)ioctl(st->fd, BINDER_WRITE_READ, &bwr);
  }
  uint8_t rbuf[4096];
  for (;;) {
    struct binder_write_read bwr;
    memset(&bwr, 0, sizeof(bwr));
    bwr.read_buffer = (binder_uintptr_t)(uintptr_t)rbuf;
    bwr.read_size = sizeof(rbuf);
    if (ioctl(st->fd, BINDER_WRITE_READ, &bwr) != 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (bwr.read_consumed > 0) {
      (void)hwb_process_readbuf(st, rbuf, (size_t)bwr.read_consumed, NULL, NULL);
    }
  }
}

#endif  /* SAILDROID_HWBINDER_H */
