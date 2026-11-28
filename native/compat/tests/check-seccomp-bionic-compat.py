#!/usr/bin/env python3
"""Verify getrlimit/setrlimit/pthread_getattr_np under Chromium-style Android seccomp-BPF."""
from pathlib import Path
import argparse
import os
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[3]

HARNESS_C = r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile sig_atomic_t g_sigsys_nr = 0;

static void on_sigsys(int sig, siginfo_t *info, void *uctx) {
    (void)sig;
    (void)uctx;
    int nr = info ? info->si_syscall : -1;
    g_sigsys_nr = nr;
    char msg[64];
    int len = snprintf(msg, sizeof(msg), "SECCOMP_TRAP=nr:%d\n", nr);
    if (len > 0) {
        ssize_t ignored = write(2, msg, (size_t)len);
        (void)ignored;
    }
    _exit(80 + (nr & 0x3f));
}

static int install_chromium_android_seccomp(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_sigsys;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    if (sigaction(SIGSYS, &sa, NULL) != 0) {
        perror("sigaction");
        return -1;
    }

#if defined(__aarch64__)
    const uint32_t expected_arch = AUDIT_ARCH_AARCH64;
#elif defined(__x86_64__)
    const uint32_t expected_arch = AUDIT_ARCH_X86_64;
#else
#error Unsupported architecture
#endif

    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, expected_arch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)SYS_sched_getaffinity, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)SYS_prlimit64, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
#ifdef SYS_rseq
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)SYS_rseq, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
#endif
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {
        .len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
        .filter = filter,
    };
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("PR_SET_NO_NEW_PRIVS");
        return -1;
    }
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        perror("PR_SET_SECCOMP");
        return -1;
    }
    return 0;
}

static int verify_stack_bounds(const char *label, int expect_guard) {
    volatile uintptr_t sp_local = 0;
    uintptr_t sp_addr = (uintptr_t)&sp_local;
    pthread_attr_t attr;
    int rc = pthread_getattr_np(pthread_self(), &attr);
    if (rc != 0) {
        fprintf(stderr, "FAIL %s: pthread_getattr_np returned %d (%s)\n",
                label, rc, strerror(rc));
        return -1;
    }
    void *base = NULL;
    size_t size = 0;
    size_t guard = 0;
    if (pthread_attr_getstack(&attr, &base, &size) != 0) {
        fprintf(stderr, "FAIL %s: pthread_attr_getstack failed\n", label);
        pthread_attr_destroy(&attr);
        return -1;
    }
    (void)pthread_attr_getguardsize(&attr, &guard);
    pthread_attr_destroy(&attr);

    uintptr_t b = (uintptr_t)base;
    if (!base || size < 65536 || sp_addr < b || sp_addr >= b + size) {
        fprintf(stderr, "FAIL %s: invalid stack base=%p size=%zu sp=%p\n",
                label, base, size, (void *)sp_addr);
        return -1;
    }
    if (expect_guard && guard == 0) {
        fprintf(stderr, "FAIL %s: expected nonzero worker guard size\n", label);
        return -1;
    }
    return 0;
}

static void *worker_entry(void *arg) {
    (void)arg;
    return verify_stack_bounds("worker", 1) == 0 ? (void *)(uintptr_t)1 : NULL;
}

int main(int argc, char **argv) {
    int check_bionic = (argc > 1 && strcmp(argv[1], "--with-preload") == 0);
    if (install_chromium_android_seccomp() != 0) {
        return 2;
    }

    struct rlimit rl;
    if (getrlimit(RLIMIT_DATA, &rl) != 0 ||
        getrlimit(RLIMIT_STACK, &rl) != 0 ||
        getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        fprintf(stderr, "FAIL getrlimit errno=%d\n", errno);
        return 3;
    }
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        fprintf(stderr, "FAIL setrlimit errno=%d\n", errno);
        return 4;
    }

    struct rlimit64 rl64;
    if (getrlimit64(RLIMIT_NOFILE, &rl64) != 0 ||
        setrlimit64(RLIMIT_NOFILE, &rl64) != 0) {
        fprintf(stderr, "FAIL rlimit64 errno=%d\n", errno);
        return 5;
    }

    if (check_bionic) {
        typedef int (*rlimit_get_fn)(int, struct rlimit *);
        typedef int (*rlimit_set_fn)(int, const struct rlimit *);
        rlimit_get_fn bg = (rlimit_get_fn)dlsym(RTLD_DEFAULT, "bionic_getrlimit");
        rlimit_get_fn bg64 = (rlimit_get_fn)dlsym(RTLD_DEFAULT, "bionic_getrlimit64");
        rlimit_set_fn bs = (rlimit_set_fn)dlsym(RTLD_DEFAULT, "bionic_setrlimit");
        rlimit_set_fn bs64 = (rlimit_set_fn)dlsym(RTLD_DEFAULT, "bionic_setrlimit64");
        if (!bg || !bg64 || !bs || !bs64) {
            fprintf(stderr, "FAIL missing bionic_rlimit exports\n");
            return 6;
        }
        struct rlimit brl;
        if (bg(RLIMIT_NOFILE, &brl) != 0 || bg64(RLIMIT_NOFILE, &brl) != 0 ||
            bs(RLIMIT_NOFILE, &brl) != 0 || bs64(RLIMIT_NOFILE, &brl) != 0) {
            fprintf(stderr, "FAIL bionic rlimit calls failed errno=%d\n", errno);
            return 7;
        }
    }

    if (verify_stack_bounds("main", 0) != 0) {
        return 8;
    }

    pthread_t th;
    int prc = pthread_create(&th, NULL, worker_entry, NULL);
    if (prc != 0) {
        fprintf(stderr, "FAIL pthread_create returned %d\n", prc);
        return 9;
    }
    void *res = NULL;
    if (pthread_join(th, &res) != 0 || res != (void *)(uintptr_t)1) {
        fprintf(stderr, "FAIL worker verification\n");
        return 10;
    }

    printf("SECCOMP_BIONIC_COMPAT=PASS|arch=%s|sigsys=%d\n",
#if defined(__aarch64__)
           "aarch64",
#else
           "x86_64",
#endif
           (int)g_sigsys_nr);
    return 0;
}
'''


def build_sdcompat(build_dir: Path) -> Path:
    java_home = Path(os.environ.get('JAVA_HOME', '/usr/lib/jvm/java-21-openjdk-arm64'))
    jni_inc = java_home / 'include'
    if not (jni_inc / 'jni.h').is_file():
        javac = Path(os.path.realpath(subprocess.check_output(['which', 'javac'], text=True).strip()))
        jni_inc = javac.parents[1] / 'include'
    so_path = build_dir / 'libsdcompat.so'
    cmd = [
        'gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Werror',
        f'-I{jni_inc}', f'-I{jni_inc / "linux"}',
        '-o', str(so_path), str(REPO / 'native/compat/runtime-thread.c'),
        '-ldl', '-lpthread',
    ]
    subprocess.run(cmd, check=True)
    return so_path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdcompat-so', type=Path)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='sd-seccomp-bionic-') as tmp:
        work = Path(tmp)
        sdcompat = args.sdcompat_so.resolve() if args.sdcompat_so else build_sdcompat(work)
        if not sdcompat.is_file():
            raise SystemExit(f'Missing libsdcompat.so: {sdcompat}')

        harness_src = work / 'seccomp_harness.c'
        harness_bin = work / 'seccomp_harness'
        harness_src.write_text(HARNESS_C, encoding='utf-8')
        subprocess.run(
            ['gcc', '-O2', '-Wall', '-Wextra', '-Werror', str(harness_src),
             '-o', str(harness_bin), '-lpthread', '-ldl'],
            check=True,
        )

        # Without LD_PRELOAD, glibc triggers SYS_prlimit64 trap or EPERM in pthread_getattr_np.
        unfixed = subprocess.run([str(harness_bin)], capture_output=True, text=True)
        if unfixed.returncode == 0:
            raise SystemExit(f'Expected failure without libsdcompat.so preload, got rc=0: {unfixed.stdout}')

        # With LD_PRELOAD + GLIBC_TUNABLES=glibc.pthread.rseq=0, everything must succeed cleanly.
        fixed_env = dict(
            os.environ,
            LD_PRELOAD=str(sdcompat),
            GLIBC_TUNABLES='glibc.pthread.rseq=0',
        )
        fixed = subprocess.run(
            [str(harness_bin), '--with-preload'],
            env=fixed_env,
            capture_output=True,
            text=True,
        )
        if fixed.returncode != 0 or 'SECCOMP_BIONIC_COMPAT=PASS' not in fixed.stdout:
            raise SystemExit(
                f'seccomp-bionic-compat failed rc={fixed.returncode}\n'
                f'stdout:\n{fixed.stdout}\nstderr:\n{fixed.stderr}'
            )
        print(fixed.stdout.strip(), flush=True)


if __name__ == '__main__':
    main()
