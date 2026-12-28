// saildroid-guestd — Pure C11 static ARM64 privileged guest fusion daemon.
// Runs inside AOSP 13 / 15 containers (/system/system_ext/bin/saildroid-guestd
// or bind-mounted /run/xdg/saildroid-guestd), connects directly to host
// saildroid-containerd via SDHB v2 (/run/xdg/saildroid_broker), maps the
// read-only sealed SdhbHostStatePage seqlock memfd, and handles instant (<1ms)
// host-driven Doze, battery sync, memory-factor, and keepalive probes without
// host nsenter/setns forks.
#define _GNU_SOURCE
#include "sdhb-state-abi.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
  OP_PING = 1,
  OP_HELLO = 2,
  OP_GET_STATE_FD = 3,
  OP_SUBSCRIBE_EVENTS = 4,
  OP_HOST_EVENT = 5,
  OP_KEEPALIVE_REPORT = 52,
  OP_POWER_STATE_ACK = 53,
  OP_EVENT_PUSH = 0x4000,
  OP_REPLY = 0x8000,
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
}

static bool sdhb_send(int fd, uint16_t op, uint32_t seq, int32_t status, const char *payload) {
  struct SdhbWireHeader hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.magic = SDHB_MAGIC;
  hdr.version = SDHB_VERSION_V2;
  hdr.op = op;
  hdr.seq = seq;
  hdr.status = status;
  hdr.payload_len = payload ? (uint32_t)strlen(payload) : 0u;

  struct iovec iov[2];
  iov[0].iov_base = &hdr;
  iov[0].iov_len = sizeof(hdr);
  size_t iov_cnt = 1;
  if (hdr.payload_len > 0) {
    iov[1].iov_base = (void *)payload;
    iov[1].iov_len = hdr.payload_len;
    iov_cnt = 2;
  }

  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = iov;
  msg.msg_iovlen = iov_cnt;

  for (;;) {
    ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    return n == (ssize_t)(sizeof(hdr) + hdr.payload_len);
  }
}

static bool sdhb_recv(int fd, struct SdhbWireHeader *hdr, char *buf, size_t buf_cap, int *fd_out) {
  if (fd_out) *fd_out = -1;
  struct iovec iov;
  iov.iov_base = hdr;
  iov.iov_len = sizeof(*hdr);

  char cbuf[CMSG_SPACE(sizeof(int) * SDHB_MAX_FDS)];
  memset(cbuf, 0, sizeof(cbuf));
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);

  ssize_t n = -1;
  for (;;) {
    n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  if (n != (ssize_t)sizeof(*hdr)) return false;
  if (hdr->magic != SDHB_MAGIC ||
      (hdr->version != SDHB_VERSION_V1 && hdr->version != SDHB_VERSION_V2) ||
      hdr->payload_len > SDHB_MAX_PAYLOAD) {
    return false;
  }

  for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
      size_t bytes = cm->cmsg_len - CMSG_LEN(0);
      size_t cnt = bytes / sizeof(int);
      const int *raw = (const int *)CMSG_DATA(cm);
      for (size_t i = 0; i < cnt; ++i) {
        if (i == 0 && fd_out) {
          *fd_out = raw[i];
        } else {
          close(raw[i]);
        }
      }
    }
  }

  uint32_t rem = hdr->payload_len;
  size_t pos = 0;
  char drain[512];
  while (rem > 0) {
    size_t want = rem;
    void *dst = NULL;
    if (buf && pos + 1 < buf_cap) {
      size_t avail = buf_cap - 1 - pos;
      if (want > avail) want = avail;
      dst = buf + pos;
    } else {
      if (want > sizeof(drain)) want = sizeof(drain);
      dst = drain;
    }
    ssize_t r = recv(fd, dst, want, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) {
      if (fd_out && *fd_out >= 0) {
        close(*fd_out);
        *fd_out = -1;
      }
      return false;
    }
    if (dst != drain) pos += (size_t)r;
    rem -= (uint32_t)r;
  }
  if (buf && buf_cap > 0) buf[pos] = '\0';
  return true;
}

static int run_cmd_capture(const char *const argv[], char *out_buf, size_t out_cap) {
  int pfd[2] = {-1, -1};
  if (out_buf && out_cap > 0) {
    out_buf[0] = '\0';
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
  }
  pid_t pid = fork();
  if (pid == 0) {
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) {
      dup2(dn, STDIN_FILENO);
      if (pfd[1] < 0) dup2(dn, STDOUT_FILENO);
      dup2(dn, STDERR_FILENO);
      if (dn > 2) close(dn);
    }
    if (pfd[1] >= 0) {
      close(pfd[0]);
      dup2(pfd[1], STDOUT_FILENO);
      close(pfd[1]);
    }
    execv(argv[0], (char *const *)argv);
    _exit(127);
  }
  if (pfd[1] >= 0) close(pfd[1]);
  if (pid < 0) {
    if (pfd[0] >= 0) close(pfd[0]);
    return -1;
  }
  if (pfd[0] >= 0) {
    size_t got = 0;
    while (got + 1 < out_cap) {
      ssize_t n = read(pfd[0], out_buf + got, out_cap - 1 - got);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      got += (size_t)n;
    }
    out_buf[got] = '\0';
    close(pfd[0]);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

static int run_cmd(const char *const argv[]) { return run_cmd_capture(argv, NULL, 0); }

static bool json_extract_string(const char *json, const char *key, char *out, size_t cap) {
  if (!json || !key || !out || cap == 0) return false;
  char pat[96];
  snprintf(pat, sizeof(pat), "\"%s\":\"", key);
  const char *p = strstr(json, pat);
  if (!p) return false;
  p += strlen(pat);
  size_t i = 0;
  while (*p && *p != '"' && i + 1 < cap) {
    if (*p == '\\' && p[1]) ++p;
    out[i++] = *p++;
  }
  out[i] = '\0';
  return i > 0;
}

static bool json_has_bool_true(const char *json, const char *key) {
  if (!json || !key) return false;
  char pat[96];
  snprintf(pat, sizeof(pat), "\"%s\":true", key);
  return strstr(json, pat) != NULL;
}

static void apply_battery_from_state(const struct SdhbHostStatePage *page, bool dry_run) {
  if (dry_run || !page) return;
  struct SdhbHostStatePayload st;
  if (!sdhb_state_page_read(page, &st) || st.battery_pct < 0) return;

  char lv[16], bs[16], tp[16];
  snprintf(lv, sizeof(lv), "%d", st.battery_pct);
  snprintf(bs, sizeof(bs), "%d", st.battery_status);
  snprintf(tp, sizeof(tp), "%d", st.battery_temp_decic);

  const char *c1[] = {"/system/bin/cmd", "battery", "set", "level", lv, NULL};
  const char *c2[] = {"/system/bin/cmd", "battery", "set", "status", bs, NULL};
  const char *c3[] = {"/system/bin/cmd", "battery", "set", "temp", tp, NULL};
  const char *c4[] = {"/system/bin/cmd", "battery", "set", "ac", st.ac_online ? "1" : "0", NULL};
  const char *c5[] = {"/system/bin/cmd", "battery", "set", "usb", st.usb_online ? "1" : "0", NULL};
  (void)run_cmd(c1);
  (void)run_cmd(c2);
  (void)run_cmd(c3);
  (void)run_cmd(c4);
  (void)run_cmd(c5);
}

static void probe_guest_keepalive(int sock_fd, uint32_t *seq_io, bool dry_run) {
  int audio_active = 0;
  int nav_active = 0;

  if (!dry_run) {
    char *buf = (char *)malloc(65536);
    if (buf) {
      // Check active Android AudioPlaybackConfiguration players (state:started)
      const char *aud_cmd[] = {"/system/bin/dumpsys", "audio", NULL};
      if (run_cmd_capture(aud_cmd, buf, 65536) == 0) {
        const char *p = buf;
        while ((p = strstr(p, "AudioPlaybackConfiguration")) != NULL) {
          const char *eol = strchr(p, '\n');
          size_t len = eol ? (size_t)(eol - p) : strlen(p);
          if (memmem(p, len, "state:started", 13) != NULL &&
              memmem(p, len, "USAGE_ASSISTANCE_SONIFICATION", 29) == NULL) {
            ++audio_active;
          }
          p = eol ? (eol + 1) : (p + len);
        }
      }
      // Check active GPS/navigation foreground location requests
      const char *loc_cmd[] = {"/system/bin/dumpsys", "location", NULL};
      if (run_cmd_capture(loc_cmd, buf, 65536) == 0) {
        const char *gps = strstr(buf, "gps provider:");
        if (gps && strstr(gps, "Request[") != NULL && strstr(gps, "active=true") != NULL) {
          nav_active = 1;
        }
      }
      free(buf);
    }
  }

  char rep[128];
  snprintf(rep, sizeof(rep), "{\"audio_streams\":%d,\"nav_sessions\":%d}", audio_active,
           nav_active);
  (void)sdhb_send(sock_fd, OP_KEEPALIVE_REPORT, ++(*seq_io), 0, rep);
}

static void handle_host_event(int sock_fd, uint32_t ev_seq, const char *payload,
                              const struct SdhbHostStatePage *state_page, uint32_t *seq_io,
                              bool dry_run) {
  char ev_name[64] = {0};
  if (!json_extract_string(payload, "event", ev_name, sizeof(ev_name))) return;

  int rc = 0;
  if (strcmp(ev_name, "screen_off") == 0) {
    if (!dry_run && json_has_bool_true(payload, "doze")) {
      const char *cmd[] = {"/system/bin/dumpsys", "deviceidle", "force-idle", NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "screen_on") == 0) {
    if (!dry_run) {
      const char *cmd[] = {"/system/bin/dumpsys", "deviceidle", "unforce", NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "battery_sync") == 0) {
    apply_battery_from_state(state_page, dry_run);
  } else if (strcmp(ev_name, "memory_factor") == 0) {
    char factor[32] = {0};
    if (!dry_run && json_extract_string(payload, "factor", factor, sizeof(factor))) {
      if (strcmp(factor, "NORMAL") == 0) {
        const char *cmd[] = {"/system/bin/am", "memory-factor", "reset", NULL};
        rc = run_cmd(cmd);
      } else {
        const char *cmd[] = {"/system/bin/am", "memory-factor", "set", factor, NULL};
        rc = run_cmd(cmd);
      }
    }
  } else if (strcmp(ev_name, "kill_cached") == 0) {
    if (!dry_run) {
      const char *cmd[] = {"/system/bin/am", "kill-all", NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "probe_keepalive") == 0) {
    probe_guest_keepalive(sock_fd, seq_io, dry_run);
    return;
  }

  char ack[128];
  snprintf(ack, sizeof(ack), "{\"event\":\"%s\",\"rc\":%d}", ev_name, rc);
  (void)sdhb_send(sock_fd, OP_POWER_STATE_ACK, ev_seq, rc == 0 ? 0 : -1, ack);
}

static int connect_broker(const char *sock_path) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void ignore_bionic_rt_signals(void) {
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

int main(int argc, char **argv) {
  const char *sock_path = "/run/xdg/saildroid_broker";
  bool dry_run = false;
  bool once = false;

  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
      sock_path = argv[++i];
    } else if (strcmp(argv[i], "--dry-run") == 0) {
      dry_run = true;
    } else if (strcmp(argv[i], "--once") == 0) {
      once = true;
    }
  }

  ignore_bionic_rt_signals();
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_sig);
  signal(SIGINT, on_sig);

  uint32_t seq = 1;
  char payload[8192];

  while (!g_stop) {
    int fd = connect_broker(sock_path);
    if (fd < 0) {
      if (once) return 1;
      usleep(500000);
      continue;
    }

    const struct SdhbHostStatePage *state_page = NULL;
    int state_fd = -1;

    // 1. Handshake (SDHB v2 HELLO)
    char hello[128];
    snprintf(hello, sizeof(hello), "{\"client\":\"saildroid-guestd\",\"version\":2,\"pid\":%d}",
             (int)getpid());
    struct SdhbWireHeader hdr;
    if (!sdhb_send(fd, OP_HELLO, ++seq, 0, hello) ||
        !sdhb_recv(fd, &hdr, payload, sizeof(payload), NULL)) {
      close(fd);
      if (once) return 1;
      usleep(500000);
      continue;
    }

    // 2. Request read-only sealed SdhbHostStatePage memfd
    if (sdhb_send(fd, OP_GET_STATE_FD, ++seq, 0, NULL) &&
        sdhb_recv(fd, &hdr, payload, sizeof(payload), &state_fd) && state_fd >= 0) {
      void *m = mmap(NULL, SDHB_STATE_PAGE_BYTES, PROT_READ, MAP_SHARED, state_fd, 0);
      if (m != MAP_FAILED) {
        state_page = (const struct SdhbHostStatePage *)m;
      }
      close(state_fd);
      state_fd = -1;
    }

    // 3. Subscribe to instant host push events
    if (!sdhb_send(fd, OP_SUBSCRIBE_EVENTS, ++seq, 0, "{\"role\":\"guestd\"}") ||
        !sdhb_recv(fd, &hdr, payload, sizeof(payload), NULL)) {
      if (state_page) munmap((void *)state_page, SDHB_STATE_PAGE_BYTES);
      close(fd);
      if (once) return 1;
      usleep(500000);
      continue;
    }

    // Apply initial battery sync from lock-free shared state page right on connect
    apply_battery_from_state(state_page, dry_run);

    // 4. Zero-polling event-driven loop (blocks in kernel poll() with 0 CPU wakeups!)
    while (!g_stop) {
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      int pr = poll(&pfd, 1, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) break;
      if (pfd.revents & POLLIN) {
        if (!sdhb_recv(fd, &hdr, payload, sizeof(payload), NULL)) break;
        if (hdr.op == (OP_HOST_EVENT | OP_EVENT_PUSH)) {
          handle_host_event(fd, hdr.seq, payload, state_page, &seq, dry_run);
          if (once) {
            g_stop = 1;
            break;
          }
        }
      }
    }

    if (state_page) munmap((void *)state_page, SDHB_STATE_PAGE_BYTES);
    close(fd);
    if (once) break;
    if (!g_stop) usleep(500000);
  }
  return 0;
}
