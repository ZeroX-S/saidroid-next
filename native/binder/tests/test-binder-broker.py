#!/usr/bin/env python3
"""End-to-end verification of native C11 saildroid-binder-broker via an LD_PRELOAD fake binder harness."""
from pathlib import Path
import argparse
import os
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

REPO = Path(__file__).resolve().parents[3]
BROKER_SRC = REPO / 'native/binder/saildroid-binder-broker.c'

FAKE_BINDER_C = r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

enum {
    EVT_SET_CONTEXT_MGR = 1,
    EVT_BC_CMD          = 2,
    EVT_BC_REPLY        = 3,
    EVT_BUFFER_LEAK     = 4,
};

enum {
    INJ_TRANSACTION = 1,
    INJ_DEAD_BINDER = 2,
    INJ_PTR_COOKIE  = 3,
};

struct evt_hdr {
    uint32_t kind;
    uint32_t cmd;
    uint64_t a;
    uint64_t b;
    uint32_t flags;
    uint32_t data_size;
    uint32_t offsets_size;
    uint32_t fd_count;
};

struct inj_hdr {
    uint32_t kind;
    uint32_t code;
    uint64_t target_ptr;
    uint64_t cookie;
    uint32_t flags;
    int32_t  sender_pid;
    uint32_t sender_euid;
    uint32_t data_size;
    uint32_t offsets_size;
    uint32_t reserved;
};

#define MAX_ACTIVE_BUFS 64
struct active_buf {
    uintptr_t addr;
    size_t size;
    bool in_use;
};

#define MAX_DEATH_NOTIFS 64
struct death_notif {
    uint32_t handle;
    binder_uintptr_t cookie;
    bool active;
};

static int g_fake_fd = -1;
static uint8_t *g_mmap_base = NULL;
static size_t g_mmap_size = 0;
static size_t g_mmap_cursor = 0;
static struct active_buf g_bufs[MAX_ACTIVE_BUFS];
static int g_active_count = 0;
static struct death_notif g_death_notifs[MAX_DEATH_NOTIFS];

static const char *binder_path(void) {
    const char *p = getenv("SAILDROID_BINDER_DEVICE");
    return (p && p[0]) ? p : "/home/art/runtime/binder/binder";
}

static bool is_binder_path(const char *path) {
    return path && strcmp(path, binder_path()) == 0;
}

static void fill_fake_stat(struct stat *st) {
    memset(st, 0, sizeof(*st));
    const char *mode_env = getenv("FAKE_BINDER_BAD_STAT");
    if (mode_env && strcmp(mode_env, "regular") == 0) {
        st->st_mode = S_IFREG | 0600;
        st->st_uid = getuid();
    } else if (mode_env && strcmp(mode_env, "world") == 0) {
        st->st_mode = S_IFCHR | 0666;
        st->st_uid = getuid();
    } else if (mode_env && strcmp(mode_env, "uid") == 0) {
        st->st_mode = S_IFCHR | 0600;
        st->st_uid = getuid() + 1;
    } else {
        st->st_mode = S_IFCHR | 0600;
        st->st_uid = getuid();
    }
    st->st_gid = getgid();
}

static int send_evt(const struct evt_hdr *hdr, const void *data, size_t data_len,
                    const void *offs, size_t offs_len, const int *fds, int fd_count) {
    if (g_fake_fd < 0) return -1;
    struct iovec iov[3];
    int iovcnt = 1;
    iov[0].iov_base = (void *)hdr;
    iov[0].iov_len = sizeof(*hdr);
    if (data_len > 0 && data) {
        iov[iovcnt].iov_base = (void *)data;
        iov[iovcnt].iov_len = data_len;
        iovcnt++;
    }
    if (offs_len > 0 && offs) {
        iov[iovcnt].iov_base = (void *)offs;
        iov[iovcnt].iov_len = offs_len;
        iovcnt++;
    }
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = iov;
    msg.msg_iovlen = (size_t)iovcnt;

    union {
        char buf[CMSG_SPACE(sizeof(int) * 8)];
        struct cmsghdr align;
    } cmsg_u;
    if (fd_count > 0 && fd_count <= 8) {
        memset(&cmsg_u, 0, sizeof(cmsg_u));
        msg.msg_control = cmsg_u.buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)fd_count);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)fd_count);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)fd_count);
    }

    for (;;) {
        ssize_t n = sendmsg(g_fake_fd, &msg, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        return n >= 0 ? 0 : -1;
    }
}

static uintptr_t alloc_mmap_slice(size_t bytes) {
    size_t aligned = (bytes + 7U) & ~7U;
    if (aligned == 0) aligned = 8;
    if (!g_mmap_base || aligned > g_mmap_size) return 0;
    if (g_mmap_cursor + aligned > g_mmap_size) {
        g_mmap_cursor = 0;
    }
    uintptr_t addr = (uintptr_t)(g_mmap_base + g_mmap_cursor);
    g_mmap_cursor += aligned;
    for (int i = 0; i < MAX_ACTIVE_BUFS; i++) {
        if (!g_bufs[i].in_use) {
            g_bufs[i].addr = addr;
            g_bufs[i].size = aligned;
            g_bufs[i].in_use = true;
            g_active_count++;
            return addr;
        }
    }
    return 0;
}

static bool free_mmap_slice(uintptr_t addr) {
    for (int i = 0; i < MAX_ACTIVE_BUFS; i++) {
        if (g_bufs[i].in_use && g_bufs[i].addr == addr) {
            g_bufs[i].in_use = false;
            g_active_count--;
            return true;
        }
    }
    return false;
}

int lstat(const char *path, struct stat *st) {
    if (is_binder_path(path)) {
        fill_fake_stat(st);
        return 0;
    }
    int (*real_lstat)(const char *, struct stat *) = dlsym(RTLD_NEXT, "lstat");
    return real_lstat(path, st);
}

int stat(const char *path, struct stat *st) {
    if (is_binder_path(path)) {
        fill_fake_stat(st);
        return 0;
    }
    int (*real_stat)(const char *, struct stat *) = dlsym(RTLD_NEXT, "stat");
    return real_stat(path, st);
}

int fstat(int fd, struct stat *st) {
    if (fd >= 0 && fd == g_fake_fd) {
        fill_fake_stat(st);
        return 0;
    }
    int (*real_fstat)(int, struct stat *) = dlsym(RTLD_NEXT, "fstat");
    return real_fstat(fd, st);
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    if (is_binder_path(path)) {
        fill_fake_stat(st);
        return 0;
    }
    int (*real_fstatat)(int, const char *, struct stat *, int) =
        dlsym(RTLD_NEXT, "fstatat");
    return real_fstatat(dirfd, path, st, flags);
}

static int open_fake_binder(int flags) {
    const char *sock_path = getenv("FAKE_BINDER_IPC_SOCK");
    if (!sock_path || !sock_path[0]) {
        errno = ENOENT;
        return -1;
    }
    int sock_flags = SOCK_SEQPACKET;
    if (flags & O_CLOEXEC) sock_flags |= SOCK_CLOEXEC;
    int fd = socket(AF_UNIX, sock_flags, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (flags & O_NONBLOCK) {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    g_fake_fd = fd;
    return fd;
}

int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (is_binder_path(path)) {
        return open_fake_binder(flags);
    }
    int (*real_open)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    return real_open(path, flags, mode);
}

int open64(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (is_binder_path(path)) {
        return open_fake_binder(flags);
    }
    int (*real_open64)(const char *, int, ...) = dlsym(RTLD_NEXT, "open64");
    return real_open64(path, flags, mode);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    if (fd >= 0 && fd == g_fake_fd) {
        (void)addr;
        (void)prot;
        (void)flags;
        (void)offset;
        void *(*real_mmap)(void *, size_t, int, int, int, off_t) =
            dlsym(RTLD_NEXT, "mmap");
        void *p = real_mmap(NULL, length, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            g_mmap_base = (uint8_t *)p;
            g_mmap_size = length;
            g_mmap_cursor = 0;
        }
        return p;
    }
    void *(*real_mmap)(void *, size_t, int, int, int, off_t) =
        dlsym(RTLD_NEXT, "mmap");
    return real_mmap(addr, length, prot, flags, fd, offset);
}

int close(int fd) {
    if (fd >= 0 && fd == g_fake_fd) {
        if (g_active_count != 0) {
            struct evt_hdr h;
            memset(&h, 0, sizeof(h));
            h.kind = EVT_BUFFER_LEAK;
            h.a = (uint64_t)g_active_count;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
        }
        g_fake_fd = -1;
    }
    int (*real_close)(int) = dlsym(RTLD_NEXT, "close");
    return real_close(fd);
}

static int handle_bc_stream(const uint8_t *buf, size_t len) {
    size_t pos = 0;
    while (pos + 4 <= len) {
        uint32_t cmd = 0;
        memcpy(&cmd, buf + pos, 4);
        pos += 4;
        struct evt_hdr h;
        memset(&h, 0, sizeof(h));
        h.kind = EVT_BC_CMD;
        h.cmd = cmd;

        switch (cmd) {
        case BC_ENTER_LOOPER:
        case BC_REGISTER_LOOPER:
        case BC_EXIT_LOOPER:
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            break;
        case BC_INCREFS:
        case BC_ACQUIRE:
        case BC_RELEASE:
        case BC_DECREFS: {
            uint32_t handle = 0;
            memcpy(&handle, buf + pos, 4);
            pos += 4;
            h.a = handle;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            break;
        }
        case BC_FREE_BUFFER: {
            binder_uintptr_t ptr = 0;
            memcpy(&ptr, buf + pos, sizeof(ptr));
            pos += sizeof(ptr);
            bool ok = free_mmap_slice((uintptr_t)ptr);
            h.a = ptr;
            h.b = ok ? 1 : 0;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            break;
        }
        case BC_REQUEST_DEATH_NOTIFICATION: {
            struct binder_handle_cookie hc;
            memcpy(&hc, buf + pos, sizeof(hc));
            pos += sizeof(hc);
            for (int i = 0; i < MAX_DEATH_NOTIFS; i++) {
                if (g_death_notifs[i].active && g_death_notifs[i].handle == hc.handle) {
                    errno = EINVAL;
                    return -1;
                }
            }
            int slot = -1;
            for (int i = 0; i < MAX_DEATH_NOTIFS; i++) {
                if (!g_death_notifs[i].active) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) {
                errno = ENOMEM;
                return -1;
            }
            g_death_notifs[slot].handle = hc.handle;
            g_death_notifs[slot].cookie = hc.cookie;
            g_death_notifs[slot].active = true;
            h.a = hc.handle;
            h.b = hc.cookie;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            break;
        }
        case BC_CLEAR_DEATH_NOTIFICATION: {
            struct binder_handle_cookie hc;
            memcpy(&hc, buf + pos, sizeof(hc));
            pos += sizeof(hc);
            for (int i = 0; i < MAX_DEATH_NOTIFS; i++) {
                if (g_death_notifs[i].active && g_death_notifs[i].handle == hc.handle &&
                    g_death_notifs[i].cookie == hc.cookie) {
                    g_death_notifs[i].active = false;
                }
            }
            h.a = hc.handle;
            h.b = hc.cookie;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            break;
        }
        case BC_DEAD_BINDER_DONE: {
            binder_uintptr_t cookie = 0;
            memcpy(&cookie, buf + pos, sizeof(cookie));
            pos += sizeof(cookie);
            for (int i = 0; i < MAX_DEATH_NOTIFS; i++) {
                if (g_death_notifs[i].active && g_death_notifs[i].cookie == cookie) {
                    g_death_notifs[i].active = false;
                }
            }
            h.a = cookie;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            break;
        }
        case BC_INCREFS_DONE:
        case BC_ACQUIRE_DONE: {
            struct binder_ptr_cookie pc;
            memcpy(&pc, buf + pos, sizeof(pc));
            pos += sizeof(pc);
            h.a = pc.ptr;
            h.b = pc.cookie;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            break;
        }
        case BC_REPLY: {
            struct binder_transaction_data tr;
            memcpy(&tr, buf + pos, sizeof(tr));
            pos += sizeof(tr);
            const uint8_t *data_ptr = (const uint8_t *)(uintptr_t)tr.data.ptr.buffer;
            const binder_size_t *off_ptr = (const binder_size_t *)(uintptr_t)tr.data.ptr.offsets;
            size_t off_count = (size_t)(tr.offsets_size / sizeof(binder_size_t));
            int fds[8];
            int fd_count = 0;
            for (size_t i = 0; i < off_count && fd_count < 8; i++) {
                size_t off = (size_t)off_ptr[i];
                if (off + sizeof(struct binder_fd_object) <= tr.data_size) {
                    struct binder_fd_object fdo;
                    memcpy(&fdo, data_ptr + off, sizeof(fdo));
                    if (fdo.hdr.type == BINDER_TYPE_FD) {
                        fds[fd_count++] = (int)fdo.fd;
                    }
                }
            }
            h.kind = EVT_BC_REPLY;
            h.cmd = BC_REPLY;
            h.flags = tr.flags;
            h.data_size = (uint32_t)tr.data_size;
            h.offsets_size = (uint32_t)tr.offsets_size;
            h.fd_count = (uint32_t)fd_count;
            send_evt(&h, data_ptr, (size_t)tr.data_size,
                     off_ptr, (size_t)tr.offsets_size, fds, fd_count);
            break;
        }
        default:
            return 0;
        }
    }
    return 0;
}

int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    if (fd >= 0 && fd == g_fake_fd) {
        if (req == (unsigned long)BINDER_VERSION) {
            struct binder_version *v = (struct binder_version *)arg;
            const char *ver_env = getenv("FAKE_BINDER_VERSION");
            v->protocol_version = ver_env ? atoi(ver_env) : BINDER_CURRENT_PROTOCOL_VERSION;
            return 0;
        }
        if (req == (unsigned long)BINDER_SET_CONTEXT_MGR) {
            struct evt_hdr h;
            memset(&h, 0, sizeof(h));
            h.kind = EVT_SET_CONTEXT_MGR;
            send_evt(&h, NULL, 0, NULL, 0, NULL, 0);
            return 0;
        }
        if (req == (unsigned long)BINDER_WRITE_READ) {
            struct binder_write_read *bwr = (struct binder_write_read *)arg;
            if (bwr->write_size > 0) {
                if (handle_bc_stream((const uint8_t *)(uintptr_t)bwr->write_buffer,
                                     (size_t)bwr->write_size) < 0) {
                    return -1;
                }
                bwr->write_consumed = bwr->write_size;
            }
            if (bwr->read_size > 0) {
                uint8_t pkt[65536];
                ssize_t n = recv(g_fake_fd, pkt, sizeof(pkt), MSG_DONTWAIT);
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        if (bwr->write_size > 0) {
                            bwr->read_consumed = 0;
                            return 0;
                        }
                        errno = EAGAIN;
                        return -1;
                    }
                    return -1;
                }
                if (n == 0) {
                    errno = ECONNREFUSED;
                    return -1;
                }
                if ((size_t)n < sizeof(struct inj_hdr)) {
                    errno = EINVAL;
                    return -1;
                }
                struct inj_hdr ih;
                memcpy(&ih, pkt, sizeof(ih));
                uint8_t *rb = (uint8_t *)(uintptr_t)bwr->read_buffer;
                if (ih.kind == INJ_TRANSACTION) {
                    size_t need = sizeof(struct inj_hdr) + ih.data_size + ih.offsets_size;
                    if ((size_t)n < need) {
                        errno = EINVAL;
                        return -1;
                    }
                    uintptr_t data_addr = alloc_mmap_slice(ih.data_size + ih.offsets_size + 16U);
                    if (!data_addr) {
                        errno = ENOMEM;
                        return -1;
                    }
                    uint8_t *dst = (uint8_t *)data_addr;
                    if (ih.data_size > 0) {
                        memcpy(dst, pkt + sizeof(ih), ih.data_size);
                    }
                    size_t off_start = (ih.data_size + 7U) & ~7U;
                    if (ih.offsets_size > 0) {
                        memcpy(dst + off_start, pkt + sizeof(ih) + ih.data_size, ih.offsets_size);
                    }
                    uint32_t br_cmd = BR_TRANSACTION;
                    struct binder_transaction_data txn;
                    memset(&txn, 0, sizeof(txn));
                    txn.target.ptr = ih.target_ptr;
                    txn.cookie = ih.cookie;
                    txn.code = ih.code;
                    txn.flags = ih.flags;
                    txn.sender_pid = ih.sender_pid;
                    txn.sender_euid = ih.sender_euid;
                    txn.data_size = ih.data_size;
                    txn.offsets_size = ih.offsets_size;
                    txn.data.ptr.buffer = (binder_uintptr_t)data_addr;
                    txn.data.ptr.offsets = ih.offsets_size ? (binder_uintptr_t)(data_addr + off_start) : 0;
                    memcpy(rb, &br_cmd, 4);
                    memcpy(rb + 4, &txn, sizeof(txn));
                    bwr->read_consumed = 4 + sizeof(txn);
                    return 0;
                }
                if (ih.kind == INJ_DEAD_BINDER) {
                    uint32_t br_cmd = BR_DEAD_BINDER;
                    binder_uintptr_t cookie = ih.cookie;
                    memcpy(rb, &br_cmd, 4);
                    memcpy(rb + 4, &cookie, sizeof(cookie));
                    bwr->read_consumed = 4 + sizeof(cookie);
                    return 0;
                }
                if (ih.kind == INJ_PTR_COOKIE) {
                    uint32_t br_cmd = ih.code;
                    struct binder_ptr_cookie pc = { .ptr = ih.target_ptr, .cookie = ih.cookie };
                    memcpy(rb, &br_cmd, 4);
                    memcpy(rb + 4, &pc, sizeof(pc));
                    bwr->read_consumed = 4 + sizeof(pc);
                    return 0;
                }
            }
            return 0;
        }
        errno = ENOTTY;
        return -1;
    }

    int (*real_ioctl)(int, unsigned long, ...) = dlsym(RTLD_NEXT, "ioctl");
    return real_ioctl(fd, req, arg);
}
'''

# Binder constants (LP64 v8)
def b_pack(a, b, c, d):
    return (ord(a) << 24) | (ord(b) << 16) | (ord(c) << 8) | d

BINDER_TYPE_BINDER = b_pack('s', 'b', '*', 0x85)
BINDER_TYPE_HANDLE = b_pack('s', 'h', '*', 0x85)
BINDER_TYPE_FD     = b_pack('f', 'd', '*', 0x85)
FLAT_BINDER_FLAG_ACCEPTS_FDS = 0x100
TF_ONE_WAY = 0x01
TF_STATUS_CODE = 0x08

# Linux ioctl numbers (LP64)
def _IO(t, nr): return (ord(t) << 8) | nr
def _IOW(t, nr, sz): return (1 << 30) | (sz << 16) | (ord(t) << 8) | nr
def _IOR(t, nr, sz): return (2 << 30) | (sz << 16) | (ord(t) << 8) | nr

BC_REPLY = _IOW('c', 1, 64)
BC_FREE_BUFFER = _IOW('c', 3, 8)
BC_INCREFS = _IOW('c', 4, 4)
BC_ACQUIRE = _IOW('c', 5, 4)
BC_RELEASE = _IOW('c', 6, 4)
BC_DECREFS = _IOW('c', 7, 4)
BC_INCREFS_DONE = _IOW('c', 8, 16)
BC_ACQUIRE_DONE = _IOW('c', 9, 16)
BC_ENTER_LOOPER = _IO('c', 12)
BC_REQUEST_DEATH_NOTIFICATION = _IOW('c', 14, 12)
BC_DEAD_BINDER_DONE = _IOW('c', 16, 8)

BR_INCREFS = _IOR('r', 7, 16)
BR_ACQUIRE = _IOR('r', 8, 16)

PING_TRANSACTION = 0x5f504e47
INTERFACE_TRANSACTION = 0x5f4e5446
GET_SERVICE_TRANSACTION = 1
CHECK_SERVICE_TRANSACTION = 2
ADD_SERVICE_TRANSACTION = 3
LIST_SERVICES_TRANSACTION = 4
LIST_BY_PREFIX_TRANSACTION = 0x5f534450

EVT_SET_CONTEXT_MGR = 1
EVT_BC_CMD = 2
EVT_BC_REPLY = 3
EVT_BUFFER_LEAK = 4

INJ_TRANSACTION = 1
INJ_DEAD_BINDER = 2
INJ_PTR_COOKIE = 3

EVT_HDR_FMT = '<IIQQIIII'
EVT_HDR_SIZE = struct.calcsize(EVT_HDR_FMT)
INJ_HDR_FMT = '<IIQQIiIIII'


def pack_string16(s: str | None) -> bytes:
    if s is None:
        return struct.pack('<i', -1)
    u16 = s.encode('utf-16-le')
    n_chars = len(u16) // 2
    raw = u16 + b'\x00\x00'
    pad = (4 - (len(raw) % 4)) % 4
    return struct.pack('<i', n_chars) + raw + (b'\x00' * pad)


def pack_string8(s: str) -> bytes:
    raw = s.encode('utf-8') + b'\x00'
    pad = (4 - (len(raw) % 4)) % 4
    return struct.pack('<i', len(s.encode('utf-8'))) + raw + (b'\x00' * pad)


def pack_interface_token(desc: str) -> bytes:
    return struct.pack('<i', 0) + pack_string16(desc)


def pack_flat_handle(handle: int) -> bytes:
    return struct.pack('<IIQQ', BINDER_TYPE_HANDLE, 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS, handle, 0)


def pack_null_binder() -> bytes:
    return struct.pack('<IIQQ', BINDER_TYPE_BINDER, 0, 0, 0)


def unpack_string16(data: bytes, offset: int = 0) -> tuple[str | None, int]:
    (length,) = struct.unpack_from('<i', data, offset)
    offset += 4
    if length == -1:
        return None, offset
    raw_len = (length + 1) * 2
    padded = (raw_len + 3) & ~3
    s = data[offset:offset + length * 2].decode('utf-16-le')
    assert data[offset + length * 2:offset + raw_len] == b'\x00\x00'
    return s, offset + padded


def unpack_flat_obj(data: bytes, offset: int = 0) -> tuple[int, int, int, int]:
    return struct.unpack_from('<IIQQ', data, offset)


def unpack_offsets(offs_bytes: bytes) -> list[int]:
    assert len(offs_bytes) % 8 == 0
    return list(struct.unpack(f'<{len(offs_bytes) // 8}Q', offs_bytes))


class FakeBinderSession:
    def __init__(self, conn: socket.socket):
        self.conn = conn
        self.conn.settimeout(5.0)
        self.events = []

    def recv_evt(self):
        raw, ancdata, _, _ = self.conn.recvmsg(65536, socket.CMSG_SPACE(8 * 4))
        assert len(raw) >= EVT_HDR_SIZE, f'short event frame: {len(raw)}'
        kind, cmd, a, b, flags, data_sz, offs_sz, fd_cnt = struct.unpack_from(EVT_HDR_FMT, raw, 0)
        pos = EVT_HDR_SIZE
        data = raw[pos:pos + data_sz]
        pos += data_sz
        offs = raw[pos:pos + offs_sz]
        fds = []
        for cmsg_level, cmsg_type, cmsg_data in ancdata:
            if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
                fds.extend(struct.unpack(f'<{len(cmsg_data) // 4}i', cmsg_data))
        assert len(fds) == fd_cnt, (len(fds), fd_cnt)
        return dict(kind=kind, cmd=cmd, a=a, b=b, flags=flags, data=data, offs=offs, fds=fds)

    def send_txn(self, target_ptr: int, code: int, data: bytes, offsets: list[int] | None = None,
                 sender_pid: int = 1001, sender_euid: int | None = None, flags: int = 0,
                 cookie: int | None = None):
        if sender_euid is None:
            sender_euid = os.getuid()
        if cookie is None:
            cookie = target_ptr
        offs_bytes = struct.pack(f'<{len(offsets)}Q', *offsets) if offsets else b''
        hdr = struct.pack(
            INJ_HDR_FMT,
            INJ_TRANSACTION, code, target_ptr, cookie, flags,
            sender_pid, sender_euid, len(data), len(offs_bytes), 0,
        )
        self.conn.sendall(hdr + data + offs_bytes)
        cmds = []
        reply = None
        freed = False
        while True:
            ev = self.recv_evt()
            if ev['kind'] == EVT_BC_CMD:
                cmds.append(ev)
                if ev['cmd'] == BC_FREE_BUFFER:
                    assert ev['b'] == 1, 'BC_FREE_BUFFER for unknown/double-freed buffer'
                    freed = True
                    if flags & TF_ONE_WAY:
                        break
            elif ev['kind'] == EVT_BC_REPLY:
                reply = ev
                if freed:
                    break
            else:
                raise AssertionError(f'unexpected event {ev}')
            if reply is not None and freed:
                break
        assert freed, 'BC_FREE_BUFFER was not emitted!'
        return reply, cmds

    def send_dead_binder(self, cookie: int):
        hdr = struct.pack(INJ_HDR_FMT, INJ_DEAD_BINDER, 0, 0, cookie, 0, 0, 0, 0, 0, 0)
        self.conn.sendall(hdr)

    def send_ptr_cookie(self, br_cmd: int, ptr: int, cookie: int):
        hdr = struct.pack(INJ_HDR_FMT, INJ_PTR_COOKIE, br_cmd, ptr, cookie, 0, 0, 0, 0, 0, 0)
        self.conn.sendall(hdr)


def ctrl_request(sock_path: Path, payload: bytes, close_write: bool = False) -> bytes:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(3.0)
        s.connect(str(sock_path))
        if payload:
            s.sendall(payload)
        if close_write:
            s.shutdown(socket.SHUT_WR)
        chunks = []
        while True:
            chunk = s.recv(256)
            if not chunk:
                break
            chunks.append(chunk)
        return b''.join(chunks)


def verify_elf_links_only_libc(binary: Path) -> None:
    out = subprocess.check_output(['readelf', '-d', str(binary)], text=True)
    needed = []
    for line in out.splitlines():
        if '(NEEDED)' in line and '[' in line:
            needed.append(line.split('[', 1)[1].split(']', 1)[0])
    assert needed == ['libc.so.6'] or all(lib.startswith(('libc.so', 'ld-linux')) for lib in needed), \
        f'broker linked unexpected libraries: {needed}'


def run_negative_startup_tests(broker_bin: Path, shim_so: Path, work: Path) -> None:
    dev = work / 'fake-binder'
    for label, extra_env, expected_log in [
        ('regular-file', {'FAKE_BINDER_BAD_STAT': 'regular'}, 'SDBINDER=device_invalid'),
        ('world-mode', {'FAKE_BINDER_BAD_STAT': 'world'}, 'SDBINDER=device_invalid'),
        ('wrong-uid', {'FAKE_BINDER_BAD_STAT': 'uid'}, 'SDBINDER=device_invalid'),
    ]:
        env = dict(os.environ, LD_PRELOAD=str(shim_so), SAILDROID_BINDER_DEVICE=str(dev), **extra_env)
        res = subprocess.run([str(broker_bin)], env=env, capture_output=True, text=True, timeout=5)
        assert res.returncode == 12 and expected_log in res.stderr, (label, res.returncode, res.stderr)

    # Wrong protocol version (7 instead of 8)
    ipc_sock = work / 'neg-ipc.sock'
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    srv.bind(str(ipc_sock))
    srv.listen(1)
    try:
        env = dict(
            os.environ,
            LD_PRELOAD=str(shim_so),
            SAILDROID_BINDER_DEVICE=str(dev),
            FAKE_BINDER_IPC_SOCK=str(ipc_sock),
            FAKE_BINDER_VERSION='7',
        )
        res = subprocess.run([str(broker_bin)], env=env, capture_output=True, text=True, timeout=5)
        assert res.returncode == 12 and 'SDBINDER=protocol_mismatch' in res.stderr, (res.returncode, res.stderr)
    finally:
        srv.close()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--broker-bin', type=Path)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='saildroid-binder-broker-test-') as tmp:
        work = Path(tmp)
        broker_bin = args.broker_bin
        if not broker_bin or not broker_bin.is_file():
            broker_bin = work / 'saildroid-binder-broker'
            subprocess.run([
                'gcc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                '-o', str(broker_bin), str(BROKER_SRC),
            ], check=True)

        verify_elf_links_only_libc(broker_bin)

        shim_c = work / 'fake_binder.c'
        shim_so = work / 'fake_binder.so'
        shim_c.write_text(FAKE_BINDER_C, encoding='utf-8')
        subprocess.run([
            'gcc', '-O2', '-Wall', '-Wextra', '-shared', '-fPIC',
            '-o', str(shim_so), str(shim_c), '-ldl',
        ], check=True)

        run_negative_startup_tests(broker_bin, shim_so, work)

        ipc_sock = work / 'binder-ipc.sock'
        ctrl_sock = work / 'ctrl.sock'
        ready_file = work / 'ready.pid'
        fake_dev = work / 'binder-dev'
        stderr_log = work / 'broker.stderr'

        srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        srv.bind(str(ipc_sock))
        srv.listen(4)
        srv.settimeout(5.0)

        env = dict(
            os.environ,
            LD_PRELOAD=str(shim_so),
            SAILDROID_BINDER_DEVICE=str(fake_dev),
            SAILDROID_CONTROL_SOCKET=str(ctrl_sock),
            SAILDROID_READY_FILE=str(ready_file),
            FAKE_BINDER_IPC_SOCK=str(ipc_sock),
        )
        log_fh = stderr_log.open('w+b')
        proc = subprocess.Popen([str(broker_bin)], env=env, stdout=subprocess.DEVNULL, stderr=log_fh)
        received_fds = []
        try:
            conn, _ = srv.accept()
            sess = FakeBinderSession(conn)

            ev_ctx = sess.recv_evt()
            assert ev_ctx['kind'] == EVT_SET_CONTEXT_MGR, ev_ctx
            ev_loop = sess.recv_evt()
            assert ev_loop['kind'] == EVT_BC_CMD and ev_loop['cmd'] == BC_ENTER_LOOPER, ev_loop

            # Wait for readiness file + control socket
            for _ in range(100):
                if ready_file.is_file() and ctrl_sock.exists():
                    break
                time.sleep(0.01)
            assert ready_file.read_text() == str(proc.pid), 'ready_file mismatch'

            # Control socket checks (including EOF-before-newline trap)
            assert ctrl_request(ctrl_sock, b'activate\n') == b'requested\n'
            assert ctrl_request(ctrl_sock, b'dump\n') == b'requested\n'
            assert ctrl_request(ctrl_sock, b'bogus\n') == b'invalid\n'
            assert ctrl_request(ctrl_sock, b'', close_write=True) == b''
            assert ctrl_request(ctrl_sock, b'partial', close_write=True) == b''
            assert ctrl_request(ctrl_sock, b'activate\n') == b'requested\n'

            # 1. ServiceManager: INTERFACE_TRANSACTION + PING_TRANSACTION
            rep, _ = sess.send_txn(0, INTERFACE_TRANSACTION, b'')
            assert rep['flags'] == 0 and len(rep['offs']) == 0
            desc, _ = unpack_string16(rep['data'])
            assert desc == 'android.os.IServiceManager', desc

            rep, _ = sess.send_txn(0, PING_TRANSACTION, b'')
            assert rep['flags'] == 0 and rep['data'] == b''

            # 2. Missing service -> null binder with offsets_size == 0
            req = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.process.com.demo.absent')
            rep, _ = sess.send_txn(0, GET_SERVICE_TRANSACTION, req)
            assert rep['flags'] == 0 and len(rep['offs']) == 0
            t, fl, bptr, ck = unpack_flat_obj(rep['data'])
            assert (t, fl, bptr, ck) == (BINDER_TYPE_BINDER, 0, 0, 0), (t, fl, bptr, ck)

            # 3. sensorservice -> NODE_SENSOR_SERVER (1), non-zero, with offset 0
            req = pack_interface_token('android.os.IServiceManager') + pack_string16('sensorservice')
            rep, _ = sess.send_txn(0, CHECK_SERVICE_TRANSACTION, req)
            assert rep['flags'] == 0 and unpack_offsets(rep['offs']) == [0]
            t, fl, bptr, ck = unpack_flat_obj(rep['data'])
            assert t == BINDER_TYPE_BINDER and bptr == 1 and ck == 1, (t, bptr, ck)

            # 4. ADD_SERVICE security checks
            # Wrong UID
            p_head = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.process.com.demo.p1')
            rep, _ = sess.send_txn(
                0, ADD_SERVICE_TRANSACTION,
                p_head + pack_flat_handle(10) + struct.pack('<ii', 0, 0),
                offsets=[len(p_head)], sender_pid=1001, sender_euid=os.getuid() + 1,
            )
            assert rep['flags'] == TF_STATUS_CODE and struct.unpack('<i', rep['data'])[0] == -1

            # Non-private name rejected
            p_head = pack_interface_token('android.os.IServiceManager') + pack_string16('clipboard')
            rep, _ = sess.send_txn(
                0, ADD_SERVICE_TRANSACTION,
                p_head + pack_flat_handle(10) + struct.pack('<ii', 0, 0),
                offsets=[len(p_head)], sender_pid=1001,
            )
            assert rep['flags'] == TF_STATUS_CODE and struct.unpack('<i', rep['data'])[0] == -1

            # Null binder rejected
            p_head = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.process.com.demo.null')
            rep, _ = sess.send_txn(
                0, ADD_SERVICE_TRANSACTION,
                p_head + pack_null_binder() + struct.pack('<ii', 0, 0),
                offsets=[], sender_pid=1001,
            )
            assert rep['flags'] == TF_STATUS_CODE and struct.unpack('<i', rep['data'])[0] == -1

            # 5. ADD_SERVICE valid services + death notification checks
            death_cookies = {}
            for name, handle, pid in [
                ('saidroid.process.com.demo.proc1', 10, 1001),
                ('saidroid.process.com.demo.proc2', 20, 1002),
                ('saidroid.process.com.other.proc3', 30, 1003),
                ('saidroid.provider.com.demo.prov1', 40, 1001),
            ]:
                p_head = pack_interface_token('android.os.IServiceManager') + pack_string16(name)
                rep, cmds = sess.send_txn(
                    0, ADD_SERVICE_TRANSACTION,
                    p_head + pack_flat_handle(handle) + struct.pack('<ii', 0, 0),
                    offsets=[len(p_head)], sender_pid=pid,
                )
                assert rep['flags'] == 0 and rep['data'] == b'' and rep['offs'] == b''
                cmd_ids = [c['cmd'] for c in cmds]
                assert BC_INCREFS in cmd_ids and BC_ACQUIRE in cmd_ids and BC_REQUEST_DEATH_NOTIFICATION in cmd_ids
                # Ensure ACQUIRE happens BEFORE BC_FREE_BUFFER
                assert cmd_ids.index(BC_ACQUIRE) < cmd_ids.index(BC_FREE_BUFFER)
                death_cmd = [c for c in cmds if c['cmd'] == BC_REQUEST_DEATH_NOTIFICATION][0]
                assert death_cmd['a'] == handle and death_cmd['b'] != 0
                death_cookies[name] = death_cmd['b']

            # Duplicate live service with different handle returns Java Parcel EX_ILLEGAL_STATE (-5)
            p_head = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.process.com.demo.proc1')
            rep, _ = sess.send_txn(
                0, ADD_SERVICE_TRANSACTION,
                p_head + pack_flat_handle(99) + struct.pack('<ii', 0, 0),
                offsets=[len(p_head)], sender_pid=1009,
            )
            assert rep['flags'] == 0 and rep['offs'] == b'', rep
            (ex_code,) = struct.unpack_from('<i', rep['data'], 0)
            ex_msg, _ = unpack_string16(rep['data'], 4)
            assert ex_code == -5 and ex_msg == 'Private process endpoint already registered', (ex_code, ex_msg)

            # GET_SERVICE returns handle 10 with offset 0
            req = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.process.com.demo.proc1')
            rep, _ = sess.send_txn(0, GET_SERVICE_TRANSACTION, req)
            assert rep['flags'] == 0 and unpack_offsets(rep['offs']) == [0]
            t, _, h, _ = unpack_flat_obj(rep['data'])
            assert t == BINDER_TYPE_HANDLE and h == 10

            # 6. LIST_SERVICES loop terminates with TF_STATUS_CODE -1
            listed = []
            idx = 0
            while True:
                req = pack_interface_token('android.os.IServiceManager') + struct.pack('<ii', idx, 15)
                rep, _ = sess.send_txn(0, LIST_SERVICES_TRANSACTION, req)
                if rep['flags'] == TF_STATUS_CODE:
                    assert struct.unpack('<i', rep['data'])[0] == -1
                    break
                name, _ = unpack_string16(rep['data'])
                listed.append(name)
                idx += 1
            assert set(listed) == {
                'sensorservice',
                'saidroid.process.com.demo.proc1',
                'saidroid.process.com.demo.proc2',
                'saidroid.process.com.other.proc3',
                'saidroid.provider.com.demo.prov1',
            }, listed

            # 7. LIST_BY_PREFIX_TRANSACTION (1-RTT broadcast optimization)
            req = (pack_interface_token('android.os.IServiceManager')
                   + pack_string16('saidroid.process.com.demo.')
                   + pack_string16('saidroid.process.com.demo.proc1'))
            rep, _ = sess.send_txn(0, LIST_BY_PREFIX_TRANSACTION, req)
            assert rep['flags'] == 0
            (cnt,) = struct.unpack_from('<i', rep['data'], 0)
            assert cnt == 1 and unpack_offsets(rep['offs']) == [4]
            t, _, h, _ = unpack_flat_obj(rep['data'], 4)
            assert t == BINDER_TYPE_HANDLE and h == 20

            req = (pack_interface_token('android.os.IServiceManager')
                   + pack_string16('saidroid.process.com.demo.')
                   + pack_string16(None))
            rep, _ = sess.send_txn(0, LIST_BY_PREFIX_TRANSACTION, req)
            (cnt,) = struct.unpack_from('<i', rep['data'], 0)
            assert cnt == 2 and unpack_offsets(rep['offs']) == [4, 28]
            handles = {unpack_flat_obj(rep['data'], 4)[2], unpack_flat_obj(rep['data'], 28)[2]}
            assert handles == {10, 20}, handles

            req = (pack_interface_token('android.os.IServiceManager')
                   + pack_string16('saidroid.process.com.none.')
                   + pack_string16(None))
            rep, _ = sess.send_txn(0, LIST_BY_PREFIX_TRANSACTION, req)
            assert struct.unpack('<i', rep['data'])[0] == 0 and rep['offs'] == b''

            # 8. SensorServer (NODE_SENSOR_SERVER == 1)
            rep, _ = sess.send_txn(1, INTERFACE_TRANSACTION, b'')
            assert unpack_string16(rep['data'])[0] == 'android.gui.SensorServer'

            for code, payload, expect_i32 in [
                (1, pack_interface_token('android.gui.SensorServer') + pack_string16('com.demo'), 0),
                (3, pack_interface_token('android.gui.SensorServer'), 0),
                (4, pack_interface_token('android.gui.SensorServer') + pack_string16('com.demo'), 0),
                (6, pack_interface_token('android.gui.SensorServer'), -38),
            ]:
                rep, _ = sess.send_txn(1, code, payload, sender_pid=1001)
                assert rep['flags'] == 0 and len(rep['data']) == 4 and len(rep['offs']) == 0
                assert struct.unpack('<i', rep['data'])[0] == expect_i32

            # Code 5 -> null binder with offsets_size == 0
            rep, _ = sess.send_txn(1, 5, pack_interface_token('android.gui.SensorServer'), sender_pid=1001)
            assert rep['flags'] == 0 and len(rep['offs']) == 0
            assert unpack_flat_obj(rep['data']) == (BINDER_TYPE_BINDER, 0, 0, 0)

            # Code 2 from unregistered PID -> null binder
            c2_req = (pack_interface_token('android.gui.SensorServer')
                      + pack_string8('com.demo') + struct.pack('<i', 0) + pack_string16('com.demo'))
            rep, _ = sess.send_txn(1, 2, c2_req, sender_pid=9999)
            assert rep['flags'] == 0 and len(rep['offs']) == 0 and unpack_flat_obj(rep['data'])[2] == 0

            # Code 2 with non-zero mode -> null binder
            c2_bad_mode = (pack_interface_token('android.gui.SensorServer')
                           + pack_string8('com.demo') + struct.pack('<i', 1) + pack_string16('com.demo'))
            rep, _ = sess.send_txn(1, 2, c2_bad_mode, sender_pid=1001)
            assert rep['flags'] == 0 and len(rep['offs']) == 0 and unpack_flat_obj(rep['data'])[2] == 0

            # Code 2 from registered PID 1001 -> valid SensorEventConnection (>= 0x10000)
            rep, _ = sess.send_txn(1, 2, c2_req, sender_pid=1001)
            assert rep['flags'] == 0 and unpack_offsets(rep['offs']) == [0]
            t, _, conn_node, conn_ck = unpack_flat_obj(rep['data'])
            assert t == BINDER_TYPE_BINDER and conn_node >= 0x10000 and conn_ck == conn_node

            # 9. SensorEventConnection
            rep, _ = sess.send_txn(conn_node, INTERFACE_TRANSACTION, b'', sender_pid=1001)
            assert unpack_string16(rep['data'])[0] == 'android.gui.SensorEventConnection'

            # Wrong PID rejected
            rep, _ = sess.send_txn(conn_node, 1, pack_interface_token('android.gui.SensorEventConnection'), sender_pid=1002)
            assert rep['flags'] == TF_STATUS_CODE and struct.unpack('<i', rep['data'])[0] == -1

            # Code 1 -> BINDER_TYPE_FD receiving real SOCK_SEQPACKET O_NONBLOCK FD
            rep, _ = sess.send_txn(conn_node, 1, pack_interface_token('android.gui.SensorEventConnection'), sender_pid=1001)
            assert rep['flags'] == 0 and unpack_offsets(rep['offs']) == [0]
            assert unpack_flat_obj(rep['data'])[0] == BINDER_TYPE_FD and len(rep['fds']) == 1
            recv_fd1 = rep['fds'][0]
            received_fds.append(recv_fd1)
            s_probe = socket.fromfd(recv_fd1, socket.AF_UNIX, socket.SOCK_SEQPACKET)
            try:
                assert s_probe.getsockopt(socket.SOL_SOCKET, socket.SO_TYPE) == socket.SOCK_SEQPACKET
            finally:
                s_probe.close()

            # Codes 2..5 -> -22 (-EINVAL)
            for code in (2, 3, 4, 5):
                rep, _ = sess.send_txn(conn_node, code, pack_interface_token('android.gui.SensorEventConnection'), sender_pid=1001)
                assert rep['flags'] == 0 and struct.unpack('<i', rep['data'])[0] == -22

            # Code 6 DESTROY WITHOUT interface token closes socketpair peer!
            rep, _ = sess.send_txn(conn_node, 6, b'', sender_pid=1001)
            assert rep['flags'] == 0 and rep['data'] == b''
            poller = select.poll()
            poller.register(recv_fd1, select.POLLHUP | select.POLLIN)
            evts = poller.poll(500)
            assert evts and (evts[0][1] & select.POLLHUP), f'peer fd did not HUP after DESTROY: {evts}'

            # Calling code 1 on destroyed connection fails
            rep, _ = sess.send_txn(conn_node, 1, pack_interface_token('android.gui.SensorEventConnection'), sender_pid=1001)
            assert rep['flags'] == TF_STATUS_CODE and struct.unpack('<i', rep['data'])[0] == -1

            # 10. Per-PID 32-connection limit + BR_DEAD_BINDER cleanup
            p2_conns = []
            for _ in range(32):
                rep, _ = sess.send_txn(1, 2, c2_req, sender_pid=1002)
                assert rep['flags'] == 0 and unpack_offsets(rep['offs']) == [0]
                node = unpack_flat_obj(rep['data'])[2]
                assert node >= 0x10000
                p2_conns.append(node)
            assert len(set(p2_conns)) == 32
            # 33rd fails
            rep, _ = sess.send_txn(1, 2, c2_req, sender_pid=1002)
            assert rep['flags'] == TF_STATUS_CODE and struct.unpack('<i', rep['data'])[0] == -1

            # Fetch receive FD from one of pid 1002's connections
            rep, _ = sess.send_txn(p2_conns[0], 1, pack_interface_token('android.gui.SensorEventConnection'), sender_pid=1002)
            assert len(rep['fds']) == 1
            recv_fd2 = rep['fds'][0]
            received_fds.append(recv_fd2)

            # 11. BR_INCREFS / BR_ACQUIRE refcount handshakes
            sess.send_ptr_cookie(BR_INCREFS, 1, 1)
            ev = sess.recv_evt()
            assert ev['kind'] == EVT_BC_CMD and ev['cmd'] == BC_INCREFS_DONE and ev['a'] == 1 and ev['b'] == 1
            sess.send_ptr_cookie(BR_ACQUIRE, 1, 1)
            ev = sess.recv_evt()
            assert ev['kind'] == EVT_BC_CMD and ev['cmd'] == BC_ACQUIRE_DONE and ev['a'] == 1 and ev['b'] == 1

            # 12. BR_DEAD_BINDER for proc2 (pid 1002, handle 20)
            c_proc2 = death_cookies['saidroid.process.com.demo.proc2']
            sess.send_dead_binder(c_proc2)
            ev1 = sess.recv_evt()
            ev2 = sess.recv_evt()
            ev3 = sess.recv_evt()
            assert (ev1['cmd'], ev1['a']) == (BC_DEAD_BINDER_DONE, c_proc2), ev1
            assert (ev2['cmd'], ev2['a']) == (BC_RELEASE, 20), ev2
            assert (ev3['cmd'], ev3['a']) == (BC_DECREFS, 20), ev3

            # proc2 is evicted from service table
            req = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.process.com.demo.proc2')
            rep, _ = sess.send_txn(0, CHECK_SERVICE_TRANSACTION, req)
            assert rep['flags'] == 0 and len(rep['offs']) == 0 and unpack_flat_obj(rep['data']) == (BINDER_TYPE_BINDER, 0, 0, 0)

            # pid 1002's sensor connections were all closed -> recv_fd2 gets POLLHUP
            poller = select.poll()
            poller.register(recv_fd2, select.POLLHUP | select.POLLIN)
            evts = poller.poll(500)
            assert evts and (evts[0][1] & select.POLLHUP), f'sensor conn did not HUP after BR_DEAD_BINDER: {evts}'

            # 12b. Multi-authority registration sharing one IBinder handle + single BR_DEAD_BINDER eviction
            p_head = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.provider.com.demo.multi1')
            rep, cmds1 = sess.send_txn(
                0, ADD_SERVICE_TRANSACTION,
                p_head + pack_flat_handle(45) + struct.pack('<ii', 0, 0),
                offsets=[len(p_head)], sender_pid=1001,
            )
            assert rep['flags'] == 0 and rep['data'] == b'' and rep['offs'] == b''
            cmd_ids1 = [c['cmd'] for c in cmds1]
            assert BC_INCREFS in cmd_ids1 and BC_ACQUIRE in cmd_ids1 and BC_REQUEST_DEATH_NOTIFICATION in cmd_ids1
            assert cmd_ids1.index(BC_ACQUIRE) < cmd_ids1.index(BC_FREE_BUFFER)
            multi_cookie = [c for c in cmds1 if c['cmd'] == BC_REQUEST_DEATH_NOTIFICATION][0]['b']
            assert multi_cookie != 0

            p_head = pack_interface_token('android.os.IServiceManager') + pack_string16('saidroid.provider.com.demo.multi2')
            rep, cmds2 = sess.send_txn(
                0, ADD_SERVICE_TRANSACTION,
                p_head + pack_flat_handle(45) + struct.pack('<ii', 0, 0),
                offsets=[len(p_head)], sender_pid=1001,
            )
            assert rep['flags'] == 0 and rep['data'] == b'' and rep['offs'] == b''
            cmd_ids2 = [c['cmd'] for c in cmds2]
            assert cmd_ids2 == [BC_FREE_BUFFER], f'expected zero extra refcount/death cmds on shared handle, got {cmd_ids2}'

            for mname in ('saidroid.provider.com.demo.multi1', 'saidroid.provider.com.demo.multi2'):
                req = pack_interface_token('android.os.IServiceManager') + pack_string16(mname)
                rep, _ = sess.send_txn(0, GET_SERVICE_TRANSACTION, req)
                assert rep['flags'] == 0 and unpack_offsets(rep['offs']) == [0]
                t, _, h, _ = unpack_flat_obj(rep['data'])
                assert t == BINDER_TYPE_HANDLE and h == 45, (mname, t, h)

            req = (pack_interface_token('android.os.IServiceManager')
                   + pack_string16('saidroid.provider.com.demo.multi')
                   + pack_string16(None))
            rep, _ = sess.send_txn(0, LIST_BY_PREFIX_TRANSACTION, req)
            (cnt,) = struct.unpack_from('<i', rep['data'], 0)
            assert cnt == 2 and unpack_offsets(rep['offs']) == [4, 28], (cnt, rep['offs'])
            assert unpack_flat_obj(rep['data'], 4)[2] == 45 and unpack_flat_obj(rep['data'], 28)[2] == 45

            # Single BR_DEAD_BINDER for handle 45 evicts BOTH multi1 and multi2 once
            sess.send_dead_binder(multi_cookie)
            ev1 = sess.recv_evt()
            ev2 = sess.recv_evt()
            ev3 = sess.recv_evt()
            assert (ev1['cmd'], ev1['a']) == (BC_DEAD_BINDER_DONE, multi_cookie), ev1
            assert (ev2['cmd'], ev2['a']) == (BC_RELEASE, 45), ev2
            assert (ev3['cmd'], ev3['a']) == (BC_DECREFS, 45), ev3

            for mname in ('saidroid.provider.com.demo.multi1', 'saidroid.provider.com.demo.multi2'):
                req = pack_interface_token('android.os.IServiceManager') + pack_string16(mname)
                rep, _ = sess.send_txn(0, CHECK_SERVICE_TRANSACTION, req)
                assert rep['flags'] == 0 and len(rep['offs']) == 0
                assert unpack_flat_obj(rep['data']) == (BINDER_TYPE_BINDER, 0, 0, 0), mname

            # 13. Clean shutdown via control socket close\n
            assert ctrl_request(ctrl_sock, b'close\n') == b'closing\n'
            rc = proc.wait(timeout=5)
            assert rc == 0, f'expected clean exit 0, got {rc}'

            # Ensure no buffer leak event arrived on close
            conn.setblocking(False)
            try:
                leftover = conn.recv(64)
                assert leftover == b'', f'unexpected leftover event on close: {leftover!r}'
            except BlockingIOError:
                pass
            conn.close()

            log_fh.flush()
            logs = stderr_log.read_text(encoding='utf-8')
            for expected_marker in [
                f'SDBINDER=driver_configured|protocol=8|pid={proc.pid}',
                f'SDBINDER=context_manager|pid={proc.pid}',
                f'SDBINDER=registry_ready|pid={proc.pid}',
                'SDBINDER=endpoint_registered|name=saidroid.process.com.demo.proc1|pid=1001',
                'SDBINDER=add_service_duplicate|name=saidroid.process.com.demo.proc1|existing_handle=10|new_handle=99|pid=1009',
                'SDBINDER=dump|services=0|sensor_conns=0',
            ]:
                assert expected_marker in logs, f'missing log {expected_marker!r} in:\n{logs}'

            print('BINDER_BROKER=PASS|cases=elf-libc-only,negative-startup,control-socket,ism-wire,list-by-prefix,sensor-server,sensor-fd-pass,sensor-destroy,sensor-32-cap,refcounts,dead-binder-eviction,multi-authority,clean-close')
        finally:
            for fd in received_fds:
                try:
                    os.close(fd)
                except OSError:
                    pass
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            log_fh.close()
            srv.close()


if __name__ == '__main__':
    main()
