#pragma once
// SDHB v1/v2 — SailDroid Container HAL Broker wire protocol (AF_UNIX SOCK_STREAM +
// SCM_RIGHTS FD passing + SO_PEERCRED credential verification + read-only sealed
// memfd seqlock host state page).
// Connects guest AOSP 13 / 15 virtual HALs, saildroid-guestd, and SailDroidSystemBridge
// to pure Sailfish OS native host bridges with zero shell/nsenter overhead.

#include "sdhb-state-abi.h"
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace saildroid::hal {

constexpr uint32_t kSdhbMagic = SDHB_MAGIC;
constexpr uint16_t kSdhbVersion = SDHB_VERSION_V1;
constexpr uint16_t kSdhbVersionV2 = SDHB_VERSION_V2;
constexpr uint32_t kSdhbMaxPayload = SDHB_MAX_PAYLOAD;
constexpr int kSdhbMaxFds = SDHB_MAX_FDS;

enum SdhbOp : uint16_t {
  SDHB_OP_PING = 1,
  SDHB_OP_HELLO = 2,
  SDHB_OP_GET_STATE_FD = 3,
  SDHB_OP_SUBSCRIBE_EVENTS = 4,
  SDHB_OP_HOST_EVENT = 5,
  SDHB_OP_DISPLAY_CREATE = 10,
  SDHB_OP_DISPLAY_PRESENT_DMABUF = 11,
  SDHB_OP_DISPLAY_DESTROY = 12,
  SDHB_OP_AUDIO_OPEN = 20,
  SDHB_OP_AUDIO_CLOSE = 21,
  SDHB_OP_IME_EVENT = 30,
  SDHB_OP_LAUNCH_ACTIVITY = 40,
  SDHB_OP_FORCE_STOP = 41,
  SDHB_OP_INSTALL_APK = 42,
  SDHB_OP_WAKELOCK_ACQUIRE = 50,
  SDHB_OP_WAKELOCK_RELEASE = 51,
  SDHB_OP_KEEPALIVE_REPORT = 52,
  SDHB_OP_POWER_STATE_ACK = 53,
  SDHB_OP_GUEST_LIFECYCLE_EVENT = 54,
  SDHB_OP_NOTIFICATION_POST = 60,
  SDHB_OP_NOTIFICATION_CANCEL = 61,
  SDHB_OP_CLIPBOARD_PUT = 70,
  SDHB_OP_CLIPBOARD_GET = 71,
  SDHB_OP_PERMISSION_CHECK = 80,
  SDHB_OP_MEDIA_SESSION = 90,
  SDHB_OP_SENSOR_CTRL = 100,
  SDHB_OP_LOCATION_CTRL = 110,
  SDHB_OP_EVENT_PUSH = 0x4000,
  SDHB_OP_REPLY = 0x8000,
};

using SdhbHeader = ::SdhbWireHeader;
static_assert(sizeof(SdhbHeader) == 24, "SDHB header ABI must remain 24 bytes");

inline uint64_t sdhb_mono_ns() {
  struct timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

inline bool sdhb_verify_peer_uid(int sock_fd, uid_t expected_uid, pid_t *peer_pid_out = nullptr) {
  struct ucred cred{};
  socklen_t len = sizeof(cred);
  if (::getsockopt(sock_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) return false;
  if (peer_pid_out) *peer_pid_out = cred.pid;
  return cred.uid == expected_uid;
}

inline bool sdhb_send_msg(int fd, const SdhbHeader &hdr, const void *payload = nullptr,
                          const int *fds = nullptr, int nfds = 0) {
  if (fd < 0 || nfds < 0 || nfds > kSdhbMaxFds || hdr.payload_len > kSdhbMaxPayload) return false;
  struct iovec iov[2];
  iov[0].iov_base = const_cast<SdhbHeader *>(&hdr);
  iov[0].iov_len = sizeof(hdr);
  size_t iov_cnt = 1;
  if (hdr.payload_len > 0 && payload != nullptr) {
    iov[1].iov_base = const_cast<void *>(payload);
    iov[1].iov_len = hdr.payload_len;
    iov_cnt = 2;
  }

  alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * kSdhbMaxFds)];
  struct msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = iov_cnt;
  if (nfds > 0 && fds != nullptr) {
    std::memset(cbuf, 0, sizeof(cbuf));
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * static_cast<size_t>(nfds));
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * static_cast<size_t>(nfds));
    std::memcpy(CMSG_DATA(cm), fds, sizeof(int) * static_cast<size_t>(nfds));
  }

  for (;;) {
    ssize_t n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    return n == static_cast<ssize_t>(sizeof(hdr) + hdr.payload_len);
  }
}

inline bool sdhb_recv_msg(int fd, SdhbHeader &hdr, std::vector<uint8_t> &payload,
                          std::vector<int> &fds) {
  payload.clear();
  fds.clear();
  if (fd < 0) return false;

  struct iovec iov{};
  iov.iov_base = &hdr;
  iov.iov_len = sizeof(hdr);

  alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * kSdhbMaxFds)];
  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);

  ssize_t n = -1;
  for (;;) {
    n = ::recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  if (n != static_cast<ssize_t>(sizeof(hdr))) return false;
  if (hdr.magic != kSdhbMagic ||
      (hdr.version != kSdhbVersion && hdr.version != kSdhbVersionV2) ||
      hdr.payload_len > kSdhbMaxPayload) {
    return false;
  }

  for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != nullptr; cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
      size_t bytes = cm->cmsg_len - CMSG_LEN(0);
      size_t count = bytes / sizeof(int);
      const int *raw = reinterpret_cast<const int *>(CMSG_DATA(cm));
      for (size_t i = 0; i < count; ++i) fds.push_back(raw[i]);
    }
  }

  if (hdr.payload_len > 0) {
    payload.resize(hdr.payload_len);
    size_t got = 0;
    while (got < hdr.payload_len) {
      ssize_t r = ::recv(fd, payload.data() + got, hdr.payload_len - got, 0);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) {
        for (int rfd : fds) ::close(rfd);
        fds.clear();
        return false;
      }
      got += static_cast<size_t>(r);
    }
  }
  return true;
}

// Host-owned RAII shared state memfd mapped RW on the host and handed out as an
// O_RDONLY file description via SCM_RIGHTS (SDHB_OP_GET_STATE_FD) so guest
// processes can perform nanosecond lock-free seqlock reads without being able
// to mutate or resize the page.
class SdhbStateMemfd {
 public:
  SdhbStateMemfd() = default;
  SdhbStateMemfd(const SdhbStateMemfd &) = delete;
  SdhbStateMemfd &operator=(const SdhbStateMemfd &) = delete;

  bool init(const char *name = "saildroid-host-state") {
    shutdown();
    std::lock_guard<std::mutex> lk(mu_);
    int fd = static_cast<int>(
        ::syscall(__NR_memfd_create, name ? name : "saildroid-host-state",
                  static_cast<unsigned int>(MFD_CLOEXEC | MFD_ALLOW_SEALING)));
    if (fd < 0) {
      fd = static_cast<int>(
          ::syscall(__NR_memfd_create, name ? name : "saildroid-host-state",
                    static_cast<unsigned int>(MFD_CLOEXEC)));
    }
    if (fd < 0) return false;
    if (::ftruncate(fd, static_cast<off_t>(SDHB_STATE_PAGE_BYTES)) != 0) {
      ::close(fd);
      return false;
    }
    (void)::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
    void *mem = ::mmap(nullptr, SDHB_STATE_PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
      ::close(fd);
      return false;
    }
    fd_ = fd;
    page_ = static_cast<SdhbHostStatePage *>(mem);
    sdhb_state_page_init(page_);
    cached_ = page_->data;
    return true;
  }

  bool valid() const {
    std::lock_guard<std::mutex> lk(mu_);
    return fd_ >= 0 && page_ != nullptr;
  }

  // Publish full payload atomically via seqlock.
  void publish(const SdhbHostStatePayload &p) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!page_) return;
    cached_ = p;
    cached_.updated_mono_ns = sdhb_mono_ns();
    sdhb_state_page_write(page_, &cached_);
  }

  // Mutate a subset of fields under host lock and publish atomically.
  template <typename Fn>
  void update(Fn &&fn) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!page_) return;
    fn(cached_);
    cached_.updated_mono_ns = sdhb_mono_ns();
    sdhb_state_page_write(page_, &cached_);
  }

  SdhbHostStatePayload snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    SdhbHostStatePayload out{};
    if (page_ && sdhb_state_page_read(page_, &out)) return out;
    return cached_;
  }

  // Create an independent read-only FD pointing to the memfd inode so guests
  // can mmap(PROT_READ) but cannot write() or mmap(PROT_WRITE).
  int dup_readonly_fd() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return -1;
    std::string proc_path = "/proc/self/fd/" + std::to_string(fd_);
    int ro = ::open(proc_path.c_str(), O_RDONLY | O_CLOEXEC);
    return ro;
  }

  void shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    if (page_) {
      ::munmap(page_, SDHB_STATE_PAGE_BYTES);
      page_ = nullptr;
    }
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  ~SdhbStateMemfd() { shutdown(); }

 private:
  mutable std::mutex mu_;
  int fd_ = -1;
  SdhbHostStatePage *page_ = nullptr;
  SdhbHostStatePayload cached_{};
};

}  // namespace saildroid::hal
