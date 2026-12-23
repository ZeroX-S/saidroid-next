#!/usr/bin/env python3
"""Verify M0 SdKernelCaps probe and multi-kernel Sailfish OS (>=4.9 -> 6.x+) fallbacks."""
from pathlib import Path
import json
import os
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[3]
HOST_DIR = REPO / 'native/host'

PROBE_CPP = r'''
#include "kernel-caps.hpp"
#include <cassert>
#include <fcntl.h>
#include <iostream>
#include <vector>

int main() {
  SdKernelCaps caps = sd_probe_kernel_caps();
  std::cout << caps.to_json().dump() << "\n";

  // Verify dynamic page-size alignment helper works for both 4KB and 16KB pages.
  assert(sd_align_page_up(1, caps.page_size) == static_cast<size_t>(caps.page_size));
  assert(sd_align_page_up(static_cast<size_t>(caps.page_size), caps.page_size) ==
         static_cast<size_t>(caps.page_size));
  assert(sd_align_page_up(static_cast<size_t>(caps.page_size) + 1, caps.page_size) ==
         static_cast<size_t>(caps.page_size) * 2);

  // Verify sd_close_fds_from closes leaked descriptors under both close_range and /proc/self/fd fallback.
  std::vector<int> opened;
  int min_fd = 40;
  for (int i = 0; i < 4; ++i) {
    int fd = open("/dev/null", O_RDONLY);
    assert(fd >= 0);
    int duped = dup2(fd, min_fd + i);
    close(fd);
    assert(duped == min_fd + i);
    opened.push_back(duped);
  }
  assert(sd_close_fds_from(min_fd) == 0);
  for (int fd : opened) {
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
  }

  // Also explicitly exercise the /proc/self/fd fallback path even on Linux >= 5.9.
  opened.clear();
  for (int i = 0; i < 3; ++i) {
    int fd = open("/dev/null", O_RDONLY);
    assert(fd >= 0);
    int duped = dup2(fd, min_fd + 10 + i);
    close(fd);
    assert(duped == min_fd + 10 + i);
    opened.push_back(duped);
  }
  assert(sd_close_fds_from(min_fd + 10, false) == 0);
  for (int fd : opened) {
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
  }
  return 0;
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='sd-kernel-caps-') as td:
        src = Path(td) / 'probe.cpp'
        exe = Path(td) / 'probe'
        src.write_text(PROBE_CPP, encoding='utf-8')
        subprocess.run([
            'c++', '-std=c++17', '-O2', '-Wall', '-Wextra',
            '-I', str(HOST_DIR), str(src), '-o', str(exe),
        ], check=True)

        # Profile 1: Simulated Sailfish OS Linux 4.9 (Pixel 3a XL baseline)
        env_49 = dict(os.environ)
        env_49.update({
            'SAILDROID_DISABLE_PIDFD': '1',
            'SAILDROID_DISABLE_CLOSE_RANGE': '1',
            'SAILDROID_DISABLE_LANDLOCK': '1',
            'SAILDROID_DISABLE_CGROUP_FREEZE': '1',
            'SAILDROID_DISABLE_USERNS': '1',
            'SAILDROID_DISABLE_BINDERFS': '1',
            'SAILDROID_OVERRIDE_PAGE_SIZE': '4096',
        })
        out_49 = subprocess.check_output([str(exe)], env=env_49, text=True).strip()
        j49 = json.loads(out_49)
        assert j49['schema'] == 'saildroid-kernel-caps-v1', j49
        assert j49['page_kb'] == 4, j49
        assert j49['pidfd_open'] is False, j49
        assert j49['close_range'] is False, j49
        assert j49['landlock_abi'] == 0, j49
        assert j49['unpriv_userns'] is False, j49
        assert j49['binderfs'] is False, j49
        assert j49['ns_sandbox_eligible'] is False, j49
        assert j49['freeze_backend'] == 'sigstop', j49
        assert j49['sandbox_tier'] == 'tier2-seccomp-path', j49

        # Profile 2: Modern Sailfish OS / 16KB page alignment check (native probe)
        env_modern = dict(os.environ)
        for k in ('SAILDROID_DISABLE_PIDFD', 'SAILDROID_DISABLE_CLOSE_RANGE',
                  'SAILDROID_DISABLE_LANDLOCK', 'SAILDROID_DISABLE_CGROUP_FREEZE'):
            env_modern.pop(k, None)
        env_modern['SAILDROID_OVERRIDE_PAGE_SIZE'] = '16384'
        out_mod = subprocess.check_output([str(exe)], env=env_modern, text=True).strip()
        jmod = json.loads(out_mod)
        assert jmod['page_kb'] == 16, jmod
        assert jmod['kernel_release'], jmod
        assert jmod['freeze_backend'] in ('cgroup-v2', 'sigstop'), jmod
        assert jmod['sandbox_tier'] in ('tier1-landlock-seccomp', 'tier2-seccomp-path'), jmod

        print(f"KERNEL_CAPS_MATRIX=PASS|sfos49=ok|modern_release={jmod['kernel_release']}"
              f"|pidfd={jmod['pidfd_open']}|close_range={jmod['close_range']}|landlock={jmod['landlock_abi']}")


if __name__ == '__main__':
    main()
