#!/usr/bin/env python3
"""Verify M4 Zygote fork isolation: zombie reaping, FD cleanup (close_range + /proc/self/fd), PR_SET_NAME, 4KB/16KB pages."""
import os
from pathlib import Path
import subprocess
import tempfile

HARNESS = r'''
#include "kernel-caps.hpp"
#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static bool is_zombie(pid_t pid) {
  std::ifstream st("/proc/" + std::to_string(pid) + "/status");
  if (!st) return false;
  std::string line;
  while (std::getline(st, line)) {
    if (line.rfind("State:", 0) == 0) {
      return line.find('Z') != std::string::npos;
    }
  }
  return false;
}

int main() {
  // 1. Verify SA_NOCLDWAIT prevents zombies across rapid forks.
  struct sigaction sa{};
  sa.sa_handler = SIG_IGN;
  sa.sa_flags = SA_NOCLDWAIT | SA_RESTART;
  assert(sigaction(SIGCHLD, &sa, nullptr) == 0);

  pid_t spawned[8];
  for (int i = 0; i < 8; ++i) {
    pid_t c = fork();
    assert(c >= 0);
    if (c == 0) _exit(0);
    spawned[i] = c;
  }
  usleep(120000);
  for (int i = 0; i < 8; ++i) {
    assert(!is_zombie(spawned[i]));
  }

  // 2. Verify forked child FD cleanup (both close_range and /proc/self/fd) + PR_SET_NAME.
  struct sigaction dfl{};
  dfl.sa_handler = SIG_DFL;
  assert(sigaction(SIGCHLD, &dfl, nullptr) == 0);

  for (int mode = 0; mode < 2; ++mode) {
    bool use_close_range = (mode == 0);
    int leak_fd = open("/dev/null", O_RDONLY);
    assert(leak_fd >= 3);
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      close(pipefd[0]);
      // Move report pipe to fd 3, close everything >= 4.
      assert(dup2(pipefd[1], 3) == 3);
      if (pipefd[1] != 3) close(pipefd[1]);
      int dup_leak = dup(leak_fd);
      assert(dup_leak >= 4);
      assert(sd_close_fds_from(4, use_close_range) == 0);
      int leaked = (fcntl(dup_leak, F_GETFD) != -1) ? 1 : 0;
      prctl(PR_SET_NAME, "com.example.app", 0, 0, 0);
      char comm[32] = {};
      prctl(PR_GET_NAME, comm, 0, 0, 0);
      char msg[64];
      int n = snprintf(msg, sizeof(msg), "leaked=%d|comm=%s\n", leaked, comm);
      (void)write(3, msg, static_cast<size_t>(n));
      _exit(0);
    }
    close(pipefd[1]);
    close(leak_fd);
    char buf[128] = {};
    ssize_t got = read(pipefd[0], buf, sizeof(buf) - 1);
    close(pipefd[0]);
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(got > 0);
    assert(strstr(buf, "leaked=0|comm=com.example.app") != nullptr);
  }

  // 3. Dynamic page size alignment checks for 4KB and 16KB kernels.
  assert(sd_align_page_up(1, 4096) == 4096);
  assert(sd_align_page_up(4097, 4096) == 8192);
  assert(sd_align_page_up(1, 16384) == 16384);
  assert(sd_align_page_up(16385, 16384) == 32768);

  printf("ZYGOTE_FORK_ISOLATION=PASS|zombies=0|fd_cleanup=dual|prctl_name=ok|page_align=4k+16k\n");
  return 0;
}
'''


def main():
    repo = Path(__file__).resolve().parents[3]
    with tempfile.TemporaryDirectory(prefix='sd-zygote-iso-') as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / 'harness.cpp'
        src.write_text(HARNESS, encoding='utf-8')
        exe = tmp_path / 'zygote_iso'
        subprocess.run([
            'g++', '-std=c++17', '-O2', '-Wall', '-Wextra',
            '-I', str(repo / 'native/host'),
            str(src), '-o', str(exe),
        ], check=True)
        out = subprocess.check_output([str(exe)], text=True).strip()
        assert 'ZYGOTE_FORK_ISOLATION=PASS|' in out, out
        print(out)


if __name__ == '__main__':
    main()
