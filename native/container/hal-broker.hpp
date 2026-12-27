#pragma once
// SDHB v1 — SailDroid Container HAL Broker wire protocol (AF_UNIX SOCK_STREAM +
// SCM_RIGHTS FD passing + SO_PEERCRED credential verification).
// Connects guest AOSP 13 / 15 virtual HALs (HWC/Gralloc DMA-BUF, Audio, IME,
// Package/Activity lifecycle) to pure Sailfish OS native host bridges.

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

namespace saildroid::hal {

constexpr uint32_t kSdhbMagic = 0x42484453u;  // "SDHB" little-endian
constexpr uint16_t kSdhbVersion = 1;
constexpr uint32_t kSdhbMaxPayload = 1024u * 1024u;
constexpr int kSdhbMaxFds = 8;

enum SdhbOp : uint16_t {
  SDHB_OP_PING = 1,
  SDHB_OP_HELLO = 2,
  SDHB_OP_DISPLAY_CREATE = 10,
  SDHB_OP_DISPLAY_PRESENT_DMABUF = 11,
  SDHB_OP_DISPLAY_DESTROY = 12,
  SDHB_OP_AUDIO_OPEN = 20,
  SDHB_OP_AUDIO_CLOSE = 21,
  SDHB_OP_IME_EVENT = 30,
  SDHB_OP_LAUNCH_ACTIVITY = 40,
  SDHB_OP_FORCE_STOP = 41,
  SDHB_OP_INSTALL_APK = 42,
  SDHB_OP_REPLY = 0x8000,
};

struct SdhbHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t op;
  uint32_t seq;
  uint32_t payload_len;
  uint32_t display_id;
  int32_t status;
};
static_assert(sizeof(SdhbHeader) == 24, "SDHB v1 header ABI must remain 24 bytes");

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
  if (hdr.magic != kSdhbMagic || hdr.version != kSdhbVersion || hdr.payload_len > kSdhbMaxPayload) {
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

}  // namespace saildroid::hal
