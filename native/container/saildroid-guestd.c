// saildroid-guestd — Pure C11 static ARM64 privileged event-driven guest fusion daemon.
// Runs inside AOSP 13 / 15 containers (/system/system_ext/bin/saildroid-guestd
// or bind-mounted /run/xdg/saildroid-guestd), connects directly to host
// saildroid-containerd via SDHB v2 (/run/xdg/saildroid_broker), maps the
// read-only sealed SdhbHostStatePage seqlock memfd, and multiplexes:
//   1. Host SDHB v2 push commands (zero-nsenter task-direct OOM recovery launch_app,
//      state-saving park_home, Doze, battery sync, memory-factor, HWC recovery)
//   2. Persistent Android EventLog stream (`logcat -b events -v brief -T 1`) for
//      sub-millisecond `window_drawn` (`input_focus` / `wm_activity_launch_time`),
//      `activity_stopped` (`haveState=true`), `activity_task`, `task_removed`, and
//      `proc_died` (`am_proc_died` / `am_kill`) push events + in-guest draw-gate release
//   3. Zero-CPU kernel `FUTEX_WAIT` watcher on `/dev/__properties__/properties_serial`
//      for instant property change notifications (`sys.boot_completed`, `apexd.status`,
//      `init.svc.surfaceflinger`, `init.svc.vendor.hwcomposer-2-1`, `waydroid.open_windows`)
// Zero polling loops, zero fixed `usleep` delays.
#define _GNU_SOURCE
#include "sdhb-state-abi.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
  OP_PING = 1,
  OP_HELLO = 2,
  OP_GET_STATE_FD = 3,
  OP_SUBSCRIBE_EVENTS = 4,
  OP_HOST_EVENT = 5,
  OP_KEEPALIVE_REPORT = 52,
  OP_POWER_STATE_ACK = 53,
  OP_GUEST_LIFECYCLE_EVENT = 54,
  OP_EVENT_PUSH = 0x4000,
  OP_REPLY = 0x8000,
};

static volatile sig_atomic_t g_stop = 0;
static char g_gate_pkg[128] = {0};
static bool g_gate_allow_starting_window = false;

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

static void trim_inplace(char *s) {
  if (!s) return;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' ||
                     s[len - 1] == '\t')) {
    s[--len] = '\0';
  }
}

static void get_prop_val(const char *name, char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  const char *cmd[] = {"/system/bin/getprop", name, NULL};
  if (run_cmd_capture(cmd, out, cap) == 0) {
    trim_inplace(out);
  }
}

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

static bool is_safe_pkg_name(const char *s) {
  if (!s) return false;
  size_t n = strlen(s);
  if (n < 3 || n > 120 || strchr(s, '.') == NULL) return false;
  for (size_t i = 0; i < n; ++i) {
    char c = s[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_';
    if (!ok) return false;
  }
  return true;
}

static bool is_safe_comp_name(const char *s) {
  if (!s) return false;
  const char *sl = strchr(s, '/');
  if (!sl || sl == s || sl[1] == '\0') return false;
  char pkg[128];
  size_t plen = (size_t)(sl - s);
  if (plen >= sizeof(pkg)) return false;
  memcpy(pkg, s, plen);
  pkg[plen] = '\0';
  if (!is_safe_pkg_name(pkg)) return false;
  for (const char *p = sl + 1; *p; ++p) {
    char c = *p;
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '$';
    if (!ok) return false;
  }
  return true;
}

static bool is_ignored_bridge_pkg(const char *pkg) {
  return !pkg || strcmp(pkg, "org.saildroid.ime") == 0 ||
         strcmp(pkg, "com.android.systemui") == 0 ||
         strcmp(pkg, "com.android.launcher3") == 0;
}

static void json_escape_into(const char *in, char *out, size_t cap) {
  if (!out || cap == 0) return;
  size_t j = 0;
  if (in) {
    for (size_t i = 0; in[i] && j + 2 < cap; ++i) {
      unsigned char c = (unsigned char)in[i];
      if (c == '"' || c == '\\') {
        if (j + 3 >= cap) break;
        out[j++] = '\\';
        out[j++] = (char)c;
      } else if (c >= 0x20 && c < 0x7f) {
        out[j++] = (char)c;
      }
    }
  }
  out[j] = '\0';
}

static void activate_waydroid_window_now(bool dry_run) {
  if (dry_run) return;
  const char *c1[] = {"/system/bin/setprop", "waydroid.active_apps", "Waydroid", NULL};
  const char *c2[] = {"/system/bin/service", "call", "SurfaceFlinger", "1004", NULL};
  (void)run_cmd(c1);
  (void)run_cmd(c2);
}

static void ensure_guest_power_interactive(bool dry_run) {
  if (dry_run) return;
  // Pure native C++ Binder `cmd` invocations (~3ms each, zero ART JVM `app_process` spawn, and
  // zero `LockSettingsService` Keystore call which asserts in container environments!).
  // Use standard retail 30-min screen_off_timeout (1800000 ms) and retail stay_on_while_plugged_in=0
  // so anti-fraud SDKs never see Integer.MAX_VALUE or DevelopmentSettings stay-awake flag 7.
  const char *c1[] = {"/system/bin/cmd",    "settings", "put", "system",
                      "screen_off_timeout", "1800000",  NULL};
  const char *c2[] = {"/system/bin/cmd",          "settings", "put", "global",
                      "stay_on_while_plugged_in", "0",        NULL};
  const char *c3[] = {"/system/bin/cmd",     "settings", "put", "secure",
                      "lockscreen.disabled", "1",        NULL};
  const char *c4[] = {"/system/bin/cmd", "input", "keyevent", "224", NULL};
  const char *c5[] = {"/system/bin/cmd", "window", "dismiss-keyguard", NULL};
  (void)run_cmd(c1);
  (void)run_cmd(c2);
  (void)run_cmd(c3);
  (void)run_cmd(c4);
  (void)run_cmd(c5);
}

// Wait via kernel FUTEX_WAIT on `/dev/__properties__/properties_serial` until `prop_name`
// equals `expected` (or timeout_ms elapses) with zero polling sleep loops.
static bool wait_for_prop_futex(const char *prop_name, const char *expected, int timeout_ms) {
  char val[128];
  get_prop_val(prop_name, val, sizeof(val));
  if (strcmp(val, expected) == 0) return true;

  int fd = open("/dev/__properties__/properties_serial", O_RDONLY | O_CLOEXEC);
  const volatile uint32_t *serial_ptr = NULL;
  if (fd >= 0) {
    void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (m != MAP_FAILED) serial_ptr = (const volatile uint32_t *)m;
    close(fd);
  }

  struct timespec t0, now;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  while (!g_stop) {
    uint32_t cur = serial_ptr ? __atomic_load_n(serial_ptr, __ATOMIC_ACQUIRE) : 0u;
    get_prop_val(prop_name, val, sizeof(val));
    if (strcmp(val, expected) == 0) {
      if (serial_ptr) munmap((void *)serial_ptr, 4096);
      return true;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed_ms = (now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L;
    if (elapsed_ms >= timeout_ms) break;
    long rem_ms = timeout_ms - elapsed_ms;
    struct timespec fts;
    fts.tv_sec = rem_ms / 1000L;
    fts.tv_nsec = (rem_ms % 1000L) * 1000000L;
    if (serial_ptr) {
      (void)syscall(SYS_futex, (const uint32_t *)serial_ptr, FUTEX_WAIT, cur, &fts, NULL, 0);
    } else {
      struct pollfd dummy = {-1, 0, 0};
      (void)poll(&dummy, 0, (int)(rem_ms > 50 ? 50 : rem_ms));
    }
  }
  if (serial_ptr) munmap((void *)serial_ptr, 4096);
  return false;
}

static bool lookup_pkg_for_uid(int target_uid, char *out, size_t cap) {
  if (target_uid < 10000 || !out || cap == 0) return false;
  FILE *fp = fopen("/data/system/packages.list", "r");
  if (!fp) return false;
  char line[512];
  bool found = false;
  while (fgets(line, sizeof(line), fp) != NULL) {
    char pkg[128] = {0};
    int uid = -1;
    if (sscanf(line, "%127s %d", pkg, &uid) == 2 && uid == target_uid && is_safe_pkg_name(pkg)) {
      snprintf(out, cap, "%s", pkg);
      found = true;
      break;
    }
  }
  fclose(fp);
  return found;
}

static void add_unique_pkg(char pkgs[][128], int *cnt_io, int max_pkgs, const char *pkg) {
  if (!pkg || !is_safe_pkg_name(pkg) || *cnt_io >= max_pkgs) return;
  for (int i = 0; i < *cnt_io; ++i) {
    if (strcmp(pkgs[i], pkg) == 0) return;
  }
  snprintf(pkgs[*cnt_io], 128, "%s", pkg);
  ++(*cnt_io);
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
  char active_pkgs[8][128];
  int pkg_cnt = 0;

  if (!dry_run) {
    char *buf = (char *)malloc(65536);
    if (buf) {
      const char *aud_cmd[] = {"/system/bin/dumpsys", "audio", NULL};
      if (run_cmd_capture(aud_cmd, buf, 65536) == 0) {
        const char *p = buf;
        while ((p = strstr(p, "AudioPlaybackConfiguration")) != NULL) {
          const char *eol = strchr(p, '\n');
          size_t len = eol ? (size_t)(eol - p) : strlen(p);
          if (memmem(p, len, "state:started", 13) != NULL &&
              memmem(p, len, "USAGE_ASSISTANCE_SONIFICATION", 29) == NULL) {
            ++audio_active;
            const char *up = (const char *)memmem(p, len, "u/pid:", 6);
            if (up) {
              int uid = atoi(up + 6);
              char pkg[128] = {0};
              if (lookup_pkg_for_uid(uid, pkg, sizeof(pkg))) {
                add_unique_pkg(active_pkgs, &pkg_cnt, 8, pkg);
              }
            }
          }
          p = eol ? (eol + 1) : (p + len);
        }
      }
      const char *loc_cmd[] = {"/system/bin/dumpsys", "location", NULL};
      if (run_cmd_capture(loc_cmd, buf, 65536) == 0) {
        const char *gps = strstr(buf, "gps provider:");
        // Exempt ONLY genuine background turn-by-turn GNSS navigation (active hardware `gps`
        // provider request backed by a running `isForeground=true` service), never an idle
        // un-navigated map view left open when locking the screen.
        if (gps && strstr(gps, "Request[") != NULL && strstr(gps, "active=true") != NULL) {
          int nav_uid = -1;
          char nav_pkg[128] = {0};
          const char *ws = strstr(gps, "WorkSource{");
          if (ws) {
            nav_uid = atoi(ws + 11);
            (void)lookup_pkg_for_uid(nav_uid, nav_pkg, sizeof(nav_pkg));
          }
          if (nav_pkg[0] != '\0') {
            const char *svc_cmd[] = {"/system/bin/dumpsys", "activity", "services", nav_pkg, NULL};
            if (run_cmd_capture(svc_cmd, buf, 65536) == 0 &&
                strstr(buf, "isForeground=true") != NULL) {
              nav_active = 1;
              add_unique_pkg(active_pkgs, &pkg_cnt, 8, nav_pkg);
            }
          }
        }
      }
      free(buf);
    }
  }

  char rep[1280];
  size_t off = (size_t)snprintf(rep, sizeof(rep),
                                "{\"audio_streams\":%d,\"nav_sessions\":%d,\"packages\":[",
                                audio_active, nav_active);
  for (int i = 0; i < pkg_cnt && off + 140 < sizeof(rep); ++i) {
    off += (size_t)snprintf(rep + off, sizeof(rep) - off, "%s\"%s\"", (i > 0 ? "," : ""),
                            active_pkgs[i]);
  }
  snprintf(rep + off, sizeof(rep) - off, "]}");
  (void)sdhb_send(sock_fd, OP_KEEPALIVE_REPORT, ++(*seq_io), 0, rep);
}

// Extract comma-separated field `idx` inside `[f0,f1,f2,...]` from a brief EventLog line.
static bool extract_bracket_field(const char *line, int idx, char *out, size_t cap) {
  if (!line || !out || cap == 0 || idx < 0) return false;
  out[0] = '\0';
  const char *lb = strchr(line, '[');
  if (!lb) return false;
  const char *p = lb + 1;
  int cur = 0;
  int brace_depth = 0;
  while (*p && *p != '\n' && *p != '\r') {
    if (*p == '{') ++brace_depth;
    else if (*p == '}' && brace_depth > 0) --brace_depth;
    if (brace_depth == 0 && (*p == ',' || *p == ']')) {
      if (cur == idx) {
        return out[0] != '\0';
      }
      if (*p == ']') break;
      ++cur;
      ++p;
      continue;
    }
    if (cur == idx) {
      size_t len = strlen(out);
      if (len + 1 < cap) {
        out[len] = *p;
        out[len + 1] = '\0';
      }
    }
    ++p;
  }
  return false;
}

static bool extract_pkg_from_comp(const char *comp, char *pkg_out, size_t cap) {
  if (!comp || !pkg_out || cap == 0) return false;
  const char *sl = strchr(comp, '/');
  if (!sl || sl == comp) return false;
  size_t len = (size_t)(sl - comp);
  if (len >= cap) return false;
  memcpy(pkg_out, comp, len);
  pkg_out[len] = '\0';
  return is_safe_pkg_name(pkg_out);
}

// Pure C11 real-time EventLog line handler (`logcat -b events -v brief`).
// Immediately releases `g_gate_pkg` (`waydroid.active_apps=Waydroid` + `SurfaceFlinger 1004`)
// the instant the target app's real drawn window enters focus / reports `wm_activity_launch_time`.
static void process_eventlog_line(int sock_fd, uint32_t *seq_io, const char *line, bool dry_run) {
  if (!line || !line[0]) return;
  const char *tag_start = strchr(line, '/');
  if (!tag_start) tag_start = line;
  else ++tag_start;

  char msg[640];
  if (strncmp(tag_start, "wm_create_activity", 18) == 0 ||
      strncmp(tag_start, "wm_restart_activity", 19) == 0) {
    char tid_s[32], comp[256], pkg[128], comp_esc[256];
    if (extract_bracket_field(tag_start, 2, tid_s, sizeof(tid_s)) &&
        extract_bracket_field(tag_start, 3, comp, sizeof(comp)) &&
        extract_pkg_from_comp(comp, pkg, sizeof(pkg)) && !is_ignored_bridge_pkg(pkg)) {
      int tid = atoi(tid_s);
      json_escape_into(comp, comp_esc, sizeof(comp_esc));
      snprintf(msg, sizeof(msg),
               "{\"ev\":\"activity_task\",\"pkg\":\"%s\",\"comp\":\"%s\",\"task_id\":%d}",
               pkg, comp_esc, tid);
      (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
    }
    return;
  }

  if (strncmp(tag_start, "wm_task_removed", 15) == 0) {
    char tid_s[32];
    if (extract_bracket_field(tag_start, 0, tid_s, sizeof(tid_s))) {
      int tid = atoi(tid_s);
      if (tid > 0) {
        snprintf(msg, sizeof(msg), "{\"ev\":\"task_removed\",\"task_id\":%d}", tid);
        (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
      }
    }
    return;
  }

  if (strncmp(tag_start, "wm_stop_activity", 16) == 0) {
    char comp[256], pkg[128];
    if (extract_bracket_field(tag_start, 2, comp, sizeof(comp)) &&
        extract_pkg_from_comp(comp, pkg, sizeof(pkg)) && !is_ignored_bridge_pkg(pkg)) {
      snprintf(msg, sizeof(msg), "{\"ev\":\"activity_stopping\",\"pkg\":\"%s\"}", pkg);
      (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
    }
    return;
  }

  if (strncmp(tag_start, "wm_on_stop_called", 17) == 0) {
    char act[256], act_esc[256];
    if (extract_bracket_field(tag_start, 1, act, sizeof(act)) &&
        strncmp(act, "org.saildroid.ime.", 18) != 0) {
      json_escape_into(act, act_esc, sizeof(act_esc));
      snprintf(msg, sizeof(msg), "{\"ev\":\"activity_stopped\",\"activity\":\"%s\"}", act_esc);
      (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
    }
    return;
  }

  if (strncmp(tag_start, "input_focus", 11) == 0) {
    const char *fe = strstr(tag_start, "Focus entering ");
    if (!fe) return;
    fe += 15;
    while (*fe == ' ') ++fe;
    // Skip hex window hash token
    while (*fe && *fe != ' ' && *fe != ',' && *fe != ']') ++fe;
    while (*fe == ' ') ++fe;
    // On cold start (`g_gate_allow_starting_window == true`), release the Wayland draw gate as
    // soon as SystemServer's `Splash Screen <pkg>` StartingWindow enters focus (~80ms) so tapping
    // a cold-evicted Switcher Cover card immediately transitions Lipstick to fullscreen on the 1st
    // tap instead of waiting in Switcher while the cold process inflates. Hot switches keep
    // `g_gate_allow_starting_window == false` and wait for `<pkg>/<Activity>`.
    if (g_gate_allow_starting_window && strncmp(fe, "Splash Screen ", 14) == 0) {
      const char *sp = fe + 14;
      while (*sp == ' ') ++sp;
      char spkg[128];
      size_t si = 0;
      while (sp[si] && sp[si] != ' ' && sp[si] != ',' && sp[si] != ']' && sp[si] != '(' &&
             si + 1 < sizeof(spkg)) {
        spkg[si] = sp[si];
        ++si;
      }
      spkg[si] = '\0';
      if (is_safe_pkg_name(spkg) && !is_ignored_bridge_pkg(spkg)) {
        bool activated = false;
        if (g_gate_pkg[0] != '\0' && strcmp(g_gate_pkg, spkg) == 0) {
          g_gate_pkg[0] = '\0';
          g_gate_allow_starting_window = false;
          activate_waydroid_window_now(dry_run);
          activated = true;
        }
        snprintf(msg, sizeof(msg),
                 "{\"ev\":\"window_drawn\",\"pkg\":\"%s\",\"comp\":\"%s/StartingWindow\","
                 "\"src\":\"starting_window\",\"activated\":%s}",
                 spkg, spkg, activated ? "true" : "false");
        (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
      }
      return;
    }
    // Extract `<pkg>/<window>` token
    char tok[256];
    size_t ti = 0;
    while (fe[ti] && fe[ti] != ' ' && fe[ti] != ',' && fe[ti] != ']' && ti + 1 < sizeof(tok)) {
      tok[ti] = fe[ti];
      ++ti;
    }
    tok[ti] = '\0';
    char pkg[128], comp_esc[256];
    if (extract_pkg_from_comp(tok, pkg, sizeof(pkg)) && !is_ignored_bridge_pkg(pkg)) {
      bool activated = false;
      if (g_gate_pkg[0] != '\0' && strcmp(g_gate_pkg, pkg) == 0) {
        g_gate_pkg[0] = '\0';
        g_gate_allow_starting_window = false;
        activate_waydroid_window_now(dry_run);
        activated = true;
      }
      json_escape_into(tok, comp_esc, sizeof(comp_esc));
      snprintf(msg, sizeof(msg),
               "{\"ev\":\"window_drawn\",\"pkg\":\"%s\",\"comp\":\"%s\",\"src\":\"focus\","
               "\"activated\":%s}",
               pkg, comp_esc, activated ? "true" : "false");
      (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
    }
    return;
  }

  if (strncmp(tag_start, "wm_activity_launch_time", 23) == 0) {
    char comp[256], ms_s[32], pkg[128], comp_esc[256];
    if (extract_bracket_field(tag_start, 2, comp, sizeof(comp)) &&
        extract_bracket_field(tag_start, 3, ms_s, sizeof(ms_s)) &&
        extract_pkg_from_comp(comp, pkg, sizeof(pkg)) && !is_ignored_bridge_pkg(pkg)) {
      bool activated = false;
      if (g_gate_pkg[0] != '\0' && strcmp(g_gate_pkg, pkg) == 0) {
        g_gate_pkg[0] = '\0';
        g_gate_allow_starting_window = false;
        activate_waydroid_window_now(dry_run);
        activated = true;
      }
      int lms = atoi(ms_s);
      json_escape_into(comp, comp_esc, sizeof(comp_esc));
      snprintf(msg, sizeof(msg),
               "{\"ev\":\"window_drawn\",\"pkg\":\"%s\",\"comp\":\"%s\",\"launch_ms\":%d,"
               "\"src\":\"launch_time\",\"activated\":%s}",
               pkg, comp_esc, lms, activated ? "true" : "false");
      (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
    }
    return;
  }

  if (strncmp(tag_start, "am_proc_died", 12) == 0 || strncmp(tag_start, "am_kill", 7) == 0) {
    bool is_kill = (strncmp(tag_start, "am_kill", 7) == 0);
    char pid_s[32], proc[160], oom_s[32], pst_s[32];
    if (!extract_bracket_field(tag_start, 1, pid_s, sizeof(pid_s)) ||
        !extract_bracket_field(tag_start, 2, proc, sizeof(proc))) {
      return;
    }
    int oom_adj = 0;
    int proc_state = -1;
    if (extract_bracket_field(tag_start, 3, oom_s, sizeof(oom_s))) oom_adj = atoi(oom_s);
    if (!is_kill && extract_bracket_field(tag_start, 4, pst_s, sizeof(pst_s))) {
      proc_state = atoi(pst_s);
    }
    const char *col = strchr(proc, ':');
    bool is_main = (col == NULL);
    char pkg[128];
    size_t plen = col ? (size_t)(col - proc) : strlen(proc);
    if (plen == 0 || plen >= sizeof(pkg)) return;
    memcpy(pkg, proc, plen);
    pkg[plen] = '\0';
    if (!is_safe_pkg_name(pkg) || is_ignored_bridge_pkg(pkg)) return;
    if (is_main && g_gate_pkg[0] != '\0' && strcmp(g_gate_pkg, pkg) == 0) {
      g_gate_pkg[0] = '\0';
      g_gate_allow_starting_window = false;
    }
    snprintf(msg, sizeof(msg),
             "{\"ev\":\"proc_died\",\"pkg\":\"%s\",\"pid\":%d,\"main\":%s,\"oom_adj\":%d,"
             "\"proc_state\":%d,\"killed\":%s}",
             pkg, atoi(pid_s), is_main ? "true" : "false", oom_adj, proc_state,
             is_kill ? "true" : "false");
    (void)sdhb_send(sock_fd, OP_GUEST_LIFECYCLE_EVENT, ++(*seq_io), 0, msg);
    return;
  }
}

static void handle_host_event(int sock_fd, uint32_t ev_seq, const char *payload,
                              const struct SdhbHostStatePage *state_page, uint32_t *seq_io,
                              bool dry_run) {
  char ev_name[64] = {0};
  if (!json_extract_string(payload, "event", ev_name, sizeof(ev_name))) return;

  int rc = 0;
  int resumed_tid = 0;
  if (strcmp(ev_name, "screen_off") == 0) {
    if (!dry_run && json_has_bool_true(payload, "doze")) {
      const char *cmd[] = {"/system/bin/dumpsys", "deviceidle", "force-idle", NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "screen_on") == 0) {
    if (!dry_run) {
      const char *cmd[] = {"/system/bin/cmd", "deviceidle", "unforce", NULL};
      const char *wk[] = {"/system/bin/cmd", "input", "keyevent", "224", NULL};
      const char *dk[] = {"/system/bin/cmd", "window", "dismiss-keyguard", NULL};
      rc = run_cmd(cmd);
      (void)run_cmd(wk);
      (void)run_cmd(dk);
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
  } else if (strcmp(ev_name, "evict_pkg") == 0) {
    char pkg[128] = {0};
    if (!dry_run && json_extract_string(payload, "pkg", pkg, sizeof(pkg)) &&
        is_safe_pkg_name(pkg)) {
      const char *cmd[] = {"/system/bin/cmd", "activity", "make-uid-idle", pkg, NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "key_back") == 0) {
    if (!dry_run) {
      // Pure native C++ Binder `cmd input keyevent 4` (~3ms, zero ART JVM spawn!)
      const char *cmd[] = {"/system/bin/cmd", "input", "keyevent", "4", NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "trim_ui_hidden") == 0) {
    char pkg[128] = {0};
    if (!dry_run && json_extract_string(payload, "pkg", pkg, sizeof(pkg)) &&
        is_safe_pkg_name(pkg)) {
      const char *cmd[] = {"/system/bin/cmd", "activity", "send-trim-memory", pkg, "UI_HIDDEN",
                           NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "set_night_mode") == 0) {
    if (!dry_run) {
      bool dark = json_has_bool_true(payload, "dark");
      const char *cmd[] = {"/system/bin/cmd", "uimode", "night", dark ? "yes" : "no", NULL};
      rc = run_cmd(cmd);
    }
  } else if (strcmp(ev_name, "set_browser_handoff") == 0) {
    if (!dry_run) {
      bool en = json_has_bool_true(payload, "enabled");
      if (en) {
        const char *cmd[] = {"/system/bin/pm", "enable", "--user", "0",
                             "org.saildroid.ime/.SailDroidBrowserLinkActivity", NULL};
        rc = run_cmd(cmd);
      } else {
        const char *cmd[] = {"/system/bin/pm", "disable-user", "--user", "0",
                             "org.saildroid.ime/.SailDroidBrowserLinkActivity", NULL};
        rc = run_cmd(cmd);
      }
    }
  } else if (strcmp(ev_name, "launch_app") == 0) {
    char pkg[128] = {0};
    char comp[256] = {0};
    bool gate_draw = json_has_bool_true(payload, "gate_draw");
    if (json_extract_string(payload, "pkg", pkg, sizeof(pkg)) && is_safe_pkg_name(pkg)) {
      (void)json_extract_string(payload, "comp", comp, sizeof(comp));
      if (gate_draw) {
        snprintf(g_gate_pkg, sizeof(g_gate_pkg), "%s", pkg);
        g_gate_allow_starting_window = json_has_bool_true(payload, "cold_start");
      } else {
        g_gate_pkg[0] = '\0';
        g_gate_allow_starting_window = false;
        activate_waydroid_window_now(dry_run);
      }
      if (!dry_run) {
        // Ensure guest PowerManager is Awake (`mWakefulness=Awake`, `isSleeping=false`) via 3ms
        // native Binder calls (zero JVM spawn!) before starting/resuming the Activity, so a
        // post-freeze `CLOCK_MONOTONIC` jump can never leave Display 0 in HWC_POWER_MODE_OFF!
        const char *wk_cmd[] = {"/system/bin/cmd", "input", "keyevent", "224", NULL};
        const char *dk_cmd[] = {"/system/bin/cmd", "window", "dismiss-keyguard", NULL};
        (void)run_cmd(wk_cmd);
        (void)run_cmd(dk_cmd);
        // With `haveState=true` saved by opaque SailDroidHomeActivity, Android's
        // `ActivityStarter.recycleTask()` (`-f 0x10200000`) automatically executes
        // `bringingFoundTaskToFront` on the preserved Task, recreating `MainActivity` directly
        // with `savedInstanceState` (<1.0s) and completely skipping `SplashActivity`!
        if (is_safe_comp_name(comp)) {
          const char *st_cmd[] = {"/system/bin/cmd",
                                  "activity",
                                  "start-activity",
                                  "--activity-no-animation",
                                  "-a",
                                  "android.intent.action.MAIN",
                                  "-c",
                                  "android.intent.category.LAUNCHER",
                                  "-f",
                                  "0x10200000",
                                  "-n",
                                  comp,
                                  NULL};
          rc = run_cmd(st_cmd);
        } else {
          rc = 1;
        }
        if (rc != 0) {
          const char *fb_cmd[] = {"/system/bin/cmd",
                                  "activity",
                                  "start-activity",
                                  "--activity-no-animation",
                                  "-a",
                                  "android.intent.action.MAIN",
                                  "-c",
                                  "android.intent.category.LAUNCHER",
                                  "-f",
                                  "0x10200000",
                                  "-p",
                                  pkg,
                                  NULL};
          rc = run_cmd(fb_cmd);
        }
        if (!gate_draw && rc == 0) {
          const char *sf_cmd[] = {"/system/bin/service", "call", "SurfaceFlinger", "1004", NULL};
          (void)run_cmd(sf_cmd);
        }
      }
    } else {
      rc = -1;
    }
  } else if (strcmp(ev_name, "cancel_gate") == 0) {
    g_gate_pkg[0] = '\0';
    g_gate_allow_starting_window = false;
  } else if (strcmp(ev_name, "activate_window") == 0) {
    g_gate_pkg[0] = '\0';
    g_gate_allow_starting_window = false;
    activate_waydroid_window_now(dry_run);
  } else if (strcmp(ev_name, "park_home") == 0) {
    g_gate_pkg[0] = '\0';
    g_gate_allow_starting_window = false;
    if (!dry_run) {
      const char *c1[] = {"/system/bin/setprop", "waydroid.active_apps", "none", NULL};
      const char *c2[] = {"/system/bin/service", "call", "SurfaceFlinger", "1004", NULL};
      (void)run_cmd(c1);
      (void)run_cmd(c2);
      if (json_has_bool_true(payload, "save_state")) {
        const char *c3[] = {"/system/bin/cmd",
                            "activity",
                            "start-activity",
                            "--activity-no-animation",
                            "-a",
                            "android.intent.action.MAIN",
                            "-c",
                            "android.intent.category.HOME",
                            "-f",
                            "0x10200000",
                            "--ez",
                            "sd_opaque_park",
                            "true",
                            "-n",
                            "org.saildroid.ime/.SailDroidHomeActivity",
                            NULL};
        (void)run_cmd(c3);
      }
    }
  } else if (strcmp(ev_name, "sf_repaint") == 0) {
    if (!dry_run) {
      const char *c1[] = {"/system/bin/service", "call", "SurfaceFlinger", "1004", NULL};
      rc = run_cmd(c1);
    }
  } else if (strcmp(ev_name, "restart_hwc") == 0) {
    if (!dry_run) {
      const char *c1[] = {"/system/bin/setprop", "ctl.restart", "vendor.hwcomposer-2-1", NULL};
      (void)run_cmd(c1);
      (void)wait_for_prop_futex("init.svc.vendor.hwcomposer-2-1", "running", 2500);
      activate_waydroid_window_now(false);
    }
  } else if (strcmp(ev_name, "probe_keepalive") == 0) {
    probe_guest_keepalive(sock_fd, seq_io, dry_run);
    return;
  }

  char ack[192];
  snprintf(ack, sizeof(ack), "{\"event\":\"%s\",\"rc\":%d,\"task_id\":%d}", ev_name, rc,
           resumed_tid);
  (void)sdhb_send(sock_fd, OP_POWER_STATE_ACK, ev_seq, rc == 0 ? 0 : -1, ack);
}

static int connect_broker(const char *sock_path) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Event-driven inotify wait on broker socket parent directory (zero fixed polling sleeps).
static void wait_for_broker_socket_event(const char *sock_path, int max_wait_ms) {
  if (g_stop || !sock_path) return;
  char dir[256];
  snprintf(dir, sizeof(dir), "%s", sock_path);
  char *slash = strrchr(dir, '/');
  if (slash && slash != dir) *slash = '\0';
  else strcpy(dir, "/");

  int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (ifd < 0) return;
  (void)inotify_add_watch(ifd, dir, IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
  struct stat st;
  if (stat(sock_path, &st) != 0) {
    struct pollfd pfd = {ifd, POLLIN, 0};
    (void)poll(&pfd, 1, max_wait_ms);
  }
  close(ifd);
}

static pid_t spawn_eventlog_stream(const char *events_file, int *read_fd_out) {
  *read_fd_out = -1;
  if (events_file && events_file[0]) {
    int efd = open(events_file, O_RDONLY | O_CLOEXEC);
    if (efd >= 0) *read_fd_out = efd;
    return -1;
  }
  if (access("/system/bin/logcat", X_OK) != 0) return -1;
  int pfd[2] = {-1, -1};
  if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
  pid_t pid = fork();
  if (pid == 0) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    close(pfd[0]);
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) {
      dup2(dn, STDIN_FILENO);
      dup2(dn, STDERR_FILENO);
      if (dn > 2) close(dn);
    }
    dup2(pfd[1], STDOUT_FILENO);
    close(pfd[1]);
    char *const argv[] = {(char *)"/system/bin/logcat", (char *)"-b",    (char *)"events",
                          (char *)"-v",                 (char *)"brief", (char *)"-T",
                          (char *)"1",                  NULL};
    execv(argv[0], argv);
    _exit(127);
  }
  close(pfd[1]);
  if (pid < 0) {
    close(pfd[0]);
    return -1;
  }
  int fl = fcntl(pfd[0], F_GETFL, 0);
  if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
  *read_fd_out = pfd[0];
  return pid;
}

// Spawn zero-CPU kernel FUTEX_WAIT watcher on `/dev/__properties__/properties_serial`.
static pid_t spawn_prop_futex_watcher(int *read_fd_out) {
  *read_fd_out = -1;
  int sfd = open("/dev/__properties__/properties_serial", O_RDONLY | O_CLOEXEC);
  if (sfd < 0) return -1;
  close(sfd);

  int pfd[2] = {-1, -1};
  if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
  pid_t pid = fork();
  if (pid == 0) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    close(pfd[0]);
    int fd = open("/dev/__properties__/properties_serial", O_RDONLY | O_CLOEXEC);
    if (fd < 0) _exit(1);
    void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) _exit(1);
    const volatile uint32_t *serial_ptr = (const volatile uint32_t *)m;

    char prev_line[384] = {0};
    for (;;) {
      uint32_t cur = __atomic_load_n(serial_ptr, __ATOMIC_ACQUIRE);
      char bc[32], apx[32], sf[32], hwc[32], ow[32];
      get_prop_val("sys.boot_completed", bc, sizeof(bc));
      get_prop_val("apexd.status", apx, sizeof(apx));
      get_prop_val("init.svc.surfaceflinger", sf, sizeof(sf));
      get_prop_val("init.svc.vendor.hwcomposer-2-1", hwc, sizeof(hwc));
      get_prop_val("waydroid.open_windows", ow, sizeof(ow));

      char line[384];
      int n = snprintf(line, sizeof(line),
                       "{\"ev\":\"prop_state\",\"boot_completed\":%s,\"apexd\":\"%s\","
                       "\"sf_running\":%s,\"hwc_running\":%s,\"open_windows\":%d}\n",
                       (strcmp(bc, "1") == 0) ? "true" : "false", apx,
                       (strcmp(sf, "running") == 0) ? "true" : "false",
                       (strcmp(hwc, "running") == 0) ? "true" : "false",
                       (ow[0] ? atoi(ow) : 0));
      if (n > 0 && strcmp(line, prev_line) != 0) {
        memcpy(prev_line, line, sizeof(prev_line));
        if (write(pfd[1], line, (size_t)n) <= 0) break;
      }
      (void)syscall(SYS_futex, (const uint32_t *)serial_ptr, FUTEX_WAIT, cur, NULL, NULL, 0);
    }
    _exit(0);
  }
  close(pfd[1]);
  if (pid < 0) {
    close(pfd[0]);
    return -1;
  }
  int fl = fcntl(pfd[0], F_GETFL, 0);
  if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
  *read_fd_out = pfd[0];
  return pid;
}

static void reap_helper(pid_t *pid_io, int *fd_io) {
  if (*fd_io >= 0) {
    close(*fd_io);
    *fd_io = -1;
  }
  if (*pid_io > 0) {
    kill(*pid_io, SIGKILL);
    int st = 0;
    while (waitpid(*pid_io, &st, 0) < 0 && errno == EINTR) {}
    *pid_io = -1;
  }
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
  const char *events_file = NULL;
  bool dry_run = false;
  bool once = false;

  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
      sock_path = argv[++i];
    } else if (strcmp(argv[i], "--events-file") == 0 && i + 1 < argc) {
      events_file = argv[++i];
    } else if (strcmp(argv[i], "--dry-run") == 0) {
      dry_run = true;
    } else if (strcmp(argv[i], "--once") == 0) {
      once = true;
    }
  }

  ignore_bionic_rt_signals();
  signal(SIGPIPE, SIG_IGN);
  {
    struct sigaction tsa;
    memset(&tsa, 0, sizeof(tsa));
    tsa.sa_handler = on_sig;
    sigemptyset(&tsa.sa_mask);
    tsa.sa_flags = 0;  // Never SA_RESTART: SIGTERM/SIGINT must interrupt blocking recvmsg/poll
    (void)sigaction(SIGTERM, &tsa, NULL);
    (void)sigaction(SIGINT, &tsa, NULL);
  }

  uint32_t seq = 1;
  char payload[8192];

  while (!g_stop) {
    int fd = connect_broker(sock_path);
    if (fd < 0) {
      if (once) return 1;
      wait_for_broker_socket_event(sock_path, 2000);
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
      wait_for_broker_socket_event(sock_path, 1000);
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
      wait_for_broker_socket_event(sock_path, 1000);
      continue;
    }

    apply_battery_from_state(state_page, dry_run);
    if (!dry_run && !once) {
      ensure_guest_power_interactive(false);
    }

    // 4. Attach EventLog stream & kernel futex property watcher
    int ev_fd = -1;
    pid_t ev_pid = -1;
    int prop_fd = -1;
    pid_t prop_pid = -1;
    if (events_file || (!dry_run && !once)) {
      ev_pid = spawn_eventlog_stream(events_file, &ev_fd);
    }
    if (!dry_run && !once) {
      prop_pid = spawn_prop_futex_watcher(&prop_fd);
    }

    char ev_buf[4096];
    size_t ev_len = 0;
    char prop_buf[1024];
    size_t prop_len = 0;
    bool applied_post_boot_interactive = false;

    // 5. Pure zero-polling event-driven multiplex loop (blocks in kernel poll(..., -1)!)
    while (!g_stop) {
      struct pollfd pfds[3];
      int nfds = 0;
      pfds[nfds].fd = fd;
      pfds[nfds].events = POLLIN;
      pfds[nfds].revents = 0;
      int idx_broker = nfds++;

      int idx_ev = -1;
      if (ev_fd >= 0) {
        pfds[nfds].fd = ev_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        idx_ev = nfds++;
      }
      int idx_prop = -1;
      if (prop_fd >= 0) {
        pfds[nfds].fd = prop_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        idx_prop = nfds++;
      }

      int pr = poll(pfds, (nfds_t)nfds, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }

      if (idx_ev >= 0 && (pfds[idx_ev].revents & (POLLIN | POLLHUP))) {
        ssize_t r = read(ev_fd, ev_buf + ev_len, sizeof(ev_buf) - 1 - ev_len);
        if (r > 0) {
          ev_len += (size_t)r;
          ev_buf[ev_len] = '\0';
          char *start = ev_buf;
          char *nl = NULL;
          while ((nl = strchr(start, '\n')) != NULL) {
            *nl = '\0';
            process_eventlog_line(fd, &seq, start, dry_run);
            start = nl + 1;
          }
          size_t rem = strlen(start);
          if (rem >= sizeof(ev_buf) - 1) rem = 0;
          if (rem > 0 && start != ev_buf) memmove(ev_buf, start, rem);
          ev_len = rem;
        } else if (r == 0 || (pfds[idx_ev].revents & (POLLHUP | POLLERR))) {
          close(ev_fd);
          ev_fd = -1;
        }
      }

      if (idx_prop >= 0 && (pfds[idx_prop].revents & (POLLIN | POLLHUP))) {
        ssize_t r = read(prop_fd, prop_buf + prop_len, sizeof(prop_buf) - 1 - prop_len);
        if (r > 0) {
          prop_len += (size_t)r;
          prop_buf[prop_len] = '\0';
          char *start = prop_buf;
          char *nl = NULL;
          while ((nl = strchr(start, '\n')) != NULL) {
            *nl = '\0';
            if (start[0] == '{') {
              if (!applied_post_boot_interactive && !dry_run &&
                  strstr(start, "\"boot_completed\":true") != NULL) {
                applied_post_boot_interactive = true;
                ensure_guest_power_interactive(false);
              }
              (void)sdhb_send(fd, OP_GUEST_LIFECYCLE_EVENT, ++seq, 0, start);
            }
            start = nl + 1;
          }
          size_t rem = strlen(start);
          if (rem >= sizeof(prop_buf) - 1) rem = 0;
          if (rem > 0 && start != prop_buf) memmove(prop_buf, start, rem);
          prop_len = rem;
        } else if (r == 0 || (pfds[idx_prop].revents & (POLLHUP | POLLERR))) {
          close(prop_fd);
          prop_fd = -1;
        }
      }

      if (pfds[idx_broker].revents & (POLLHUP | POLLERR | POLLNVAL)) break;
      if (pfds[idx_broker].revents & POLLIN) {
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

    reap_helper(&ev_pid, &ev_fd);
    reap_helper(&prop_pid, &prop_fd);
    if (state_page) munmap((void *)state_page, SDHB_STATE_PAGE_BYTES);
    close(fd);
    if (once) break;
  }
  return 0;
}
