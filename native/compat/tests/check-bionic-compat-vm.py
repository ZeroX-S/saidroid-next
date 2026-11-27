#!/usr/bin/env python3
"""End-to-end Bionic translator & linker regression suite (S2, S3, S4, S5)."""
from pathlib import Path
import importlib.util
import os
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[3]


def load_builder():
    spec = importlib.util.spec_from_file_location(
        'build_bt', REPO / 'scripts/runtime/build-bionic-translation.py'
    )
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


def main() -> None:
    builder = load_builder()
    with tempfile.TemporaryDirectory(prefix='sd-bionic-compat-') as tmp:
        work = Path(tmp)
        bt_out = work / 'bionic'
        builder.build_bionic_translation(bt_out)
        linker = bt_out / 'libdl_bio.so.0'
        libc_bio = bt_out / 'libc_bio.so.0'
        pthread_bio = bt_out / 'libpthread_bio.so.0'

        base_env = dict(
            os.environ,
            LD_LIBRARY_PATH=f'{bt_out}:/usr/local/lib:' + os.environ.get('LD_LIBRARY_PATH', ''),
        )

        # 1. Existing + S3 extended linker ELF & load-group suites.
        subprocess.run([sys.executable, str(REPO / 'native/compat/tests/check-linker-elf-vm.py'), str(linker)],
                       env=base_env, check=True)
        subprocess.run([sys.executable, str(REPO / 'native/compat/tests/check-linker-groups-vm.py'), str(linker)],
                       env=base_env, check=True)

        # 2. S2 (dl_iterate_phdr metadata/TLS/domain, RTLD_NOLOAD, STT_OBJECT, pthread identity/setstack),
        #    S4 (__system_property_find_nth), and S5 (/proc/self/status bionic_open) contract harness.
        (work / 'config').mkdir()
        tls_lib = work / 'tls_fixture.c'
        tls_lib.write_text(
            '__thread int guest_tls_var = 77;\n'
            'typedef int (*fn_t)(void);\n'
            'fn_t collision_obj;\n'
            'extern int host_hooked_fn(void);\n'
            'int local_fn(void) { return 5; }\n'
            'int check_tls_and_obj(void) {\n'
            '  collision_obj = local_fn;\n'
            '  return guest_tls_var + collision_obj() + host_hooked_fn();\n'
            '}\n'
        )
        subprocess.run([
            'gcc', '-shared', '-fPIC', '-nostdlib', '-Wl,--hash-style=both',
            '-Wl,-z,relro', '-Wl,-z,separate-code', '-Wl,-soname,libtls_fixture.so',
            '-o', str(work / 'libtls_fixture.so'), str(tls_lib),
        ], check=True)

        host_lib = work / 'host_only.c'
        host_lib.write_text('int host_only_symbol(void) { return 9; }\n')
        subprocess.run(['gcc', '-shared', '-fPIC', '-o', str(work / 'libhost_only.so'), str(host_lib)], check=True)

        prop_file = work / 'test.build.prop'
        prop_file.write_text('ro.test.alpha=one\nro.test.beta=two\nro.test.gamma=three\n')

        harness = work / 'harness.c'
        harness.write_text(r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int bionic_collision_obj(void) { return 999; }
int bionic_host_hooked_fn(void) { return 18; }

struct phdr_seen {
    int guest_seen;
    int host_seen;
    unsigned long long adds;
    unsigned long long subs;
    size_t tls_modid;
    void *tls_data;
};

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data) {
    struct phdr_seen *s = data;
    assert(size >= sizeof(*info));
    if (!info->dlpi_name) return 0;
    if (strstr(info->dlpi_name, "libtls_fixture.so")) {
        s->guest_seen++;
        assert(info->dlpi_addr != 0);
        assert(info->dlpi_phdr != NULL && info->dlpi_phnum > 0);
        s->adds = info->dlpi_adds;
        s->subs = info->dlpi_subs;
        s->tls_modid = info->dlpi_tls_modid;
        s->tls_data = info->dlpi_tls_data;
    }
    if (strstr(info->dlpi_name, "libhost_only.so")) {
        s->host_seen++;
    }
    return 0;
}

static int sub_cb(struct dl_phdr_info *info, size_t sz, void *d) {
    (void)sz;
    unsigned long long *out = d;
    *out = info->dlpi_subs;
    return 0;
}

struct foreach_ctx {
    const void *ptrs[256];
    unsigned count;
};

static void collect_prop(const void *pi, void *cookie) {
    struct foreach_ctx *ctx = cookie;
    assert(ctx->count < 256);
    ctx->ptrs[ctx->count++] = pi;
}

static void *thread_entry(void *arg) {
    uintptr_t (*bself)(void) = arg;
    return (void *)bself();
}

int main(int argc, char **argv) {
    assert(argc == 6);
    void *pthr = dlopen(argv[3], RTLD_NOW | RTLD_GLOBAL);
    assert(pthr != NULL);
    void *libc_b = dlopen(argv[2], RTLD_NOW | RTLD_GLOBAL);
    assert(libc_b != NULL);
    void *dl_b = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    assert(dl_b != NULL);
    void *host_dso = dlopen(argv[5], RTLD_NOW | RTLD_GLOBAL);
    assert(host_dso != NULL);

    /* S5: bionic_open("/proc/self/status", O_RDONLY) returns real fd >= 0 with TracerPid:\t0 and Threads: */
    int (*bopen_fn)(char *, int, ...) = dlsym(libc_b, "bionic_open");
    assert(bopen_fn != NULL);
    char status_path[] = "/proc/self/status";
    int sfd = bopen_fn(status_path, O_RDONLY);
    assert(sfd >= 0);
    char sbuf[4096] = {0};
    ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
    assert(sn > 0);
    close(sfd);
    assert(strstr(sbuf, "TracerPid:\t0\n") != NULL);
    assert(strstr(sbuf, "Threads:\t") != NULL);

    /* S4: __system_property_find_nth matches __system_property_foreach order and NULL out of range */
    int (*prop_foreach)(void (*)(const void *, void *), void *) = dlsym(libc_b, "__system_property_foreach");
    const void *(*prop_nth)(unsigned) = dlsym(libc_b, "__system_property_find_nth");
    const void *(*bprop_nth)(unsigned) = dlsym(libc_b, "bionic___system_property_find_nth");
    int (*prop_read)(const void *, char *, char *) = dlsym(libc_b, "__system_property_read");
    assert(prop_foreach && prop_nth && bprop_nth && prop_read);
    struct foreach_ctx fctx = { .count = 0 };
    assert(prop_foreach(collect_prop, &fctx) == 0);
    assert(fctx.count >= 3);
    int saw_beta = 0;
    for (unsigned i = 0; i < fctx.count; ++i) {
        assert(prop_nth(i) == fctx.ptrs[i]);
        assert(bprop_nth(i) == fctx.ptrs[i]);
        char k[64] = {0}, v[128] = {0};
        prop_read(prop_nth(i), k, v);
        if (!strcmp(k, "ro.test.beta") && !strcmp(v, "two")) saw_beta = 1;
    }
    assert(saw_beta == 1);
    assert(prop_nth(fctx.count) == NULL);
    assert(bprop_nth(fctx.count + 100) == NULL);

    /* S2: RTLD_NOLOAD, STT_OBJECT collision, dl_iterate_phdr domain & metadata & TLS */
    void *(*bdlopen)(const char *, int) = dlsym(dl_b, "bionic_dlopen");
    void *(*bdlsym)(void *, const char *) = dlsym(dl_b, "bionic_dlsym");
    int (*bdlclose)(void *) = dlsym(dl_b, "bionic_dlclose");
    const char *(*bdlerror)(void) = dlsym(dl_b, "bionic_dlerror");
    int (*badd_path)(const char *) = dlsym(dl_b, "bionic_add_library_path");
    int (*biter)(int (*)(struct dl_phdr_info *, size_t, void *), void *) = dlsym(dl_b, "bionic_dl_iterate_phdr");
    int (*mixed_iter)(int (*)(struct dl_phdr_info *, size_t, void *), void *) = dlsym(dl_b, "sd_mixed_dl_iterate_phdr");
    assert(bdlopen && bdlsym && bdlclose && bdlerror && badd_path && biter && mixed_iter);
    assert(badd_path(argv[4]) == 0);

    char guest_path[1024];
    snprintf(guest_path, sizeof(guest_path), "%s/libtls_fixture.so", argv[4]);
    assert(bdlopen(guest_path, RTLD_NOW | RTLD_NOLOAD) == NULL);
    assert(bdlerror() != NULL);

    void *gh = bdlopen(guest_path, RTLD_NOW);
    assert(gh != NULL);
    int (*check_fn)(void) = bdlsym(gh, "check_tls_and_obj");
    assert(check_fn && check_fn() == 100);
    assert(bionic_collision_obj() == 999);

    struct phdr_seen seen = {0};
    assert(biter(phdr_cb, &seen) == 0);
    assert(seen.guest_seen == 1 && seen.host_seen == 0);
    assert(seen.adds >= 2 && seen.tls_modid >= 1 && seen.tls_data != NULL);

    struct phdr_seen mseen = {0};
    assert(mixed_iter(phdr_cb, &mseen) == 0);
    assert(mseen.guest_seen == 1 && mseen.host_seen == 1);

    unsigned long long prev_subs = seen.subs;
    assert(bdlclose(gh) == 0);
    unsigned long long latest_subs = 0;
    assert(biter(sub_cb, &latest_subs) == 0);
    assert(latest_subs == prev_subs + 1);

    /* S2: pthread-identity321 + bionic_pthread_attr_setstack */
    uintptr_t (*bself)(void) = dlsym(pthr, "bionic_pthread_self");
    int (*bcreate)(uintptr_t *, const void *, void *(*)(void *), void *) = dlsym(pthr, "bionic_pthread_create");
    int (*bjoin)(uintptr_t, void **) = dlsym(pthr, "bionic_pthread_join");
    int (*battr_init)(void *) = dlsym(pthr, "bionic_pthread_attr_init");
    int (*battr_setstack)(void *, void *, size_t) = dlsym(pthr, "bionic_pthread_attr_setstack");
    int (*battr_destroy)(void *) = dlsym(pthr, "bionic_pthread_attr_destroy");
    assert(bself && bcreate && bjoin && battr_init && battr_setstack && battr_destroy);

    char attr_buf[64] = {0};
    assert(battr_init(attr_buf) == 0);
    size_t stk_sz = 128 * 1024;
    void *stk = NULL;
    assert(posix_memalign(&stk, 4096, stk_sz) == 0);
    assert(battr_setstack(attr_buf, stk, stk_sz) == 0);
    uintptr_t th = 0;
    void *ret_val = NULL;
    assert(bcreate(&th, attr_buf, thread_entry, bself) == 0);
    assert(th != 0 && th != (uintptr_t)pthread_self());
    assert(bjoin(th, &ret_val) == 0);
    assert((uintptr_t)ret_val == th);
    assert(battr_destroy(attr_buf) == 0);
    free(stk);

    puts("BIONIC_COMPAT_CONTRACT=PASS|s2_phdr_tls_noload_obj_pthread=ok|s4_prop_nth=ok|s5_proc_status_open=ok");
    return 0;
}
''')
        subprocess.run([
            'gcc', '-O2', '-Wall', '-Wextra', '-Wl,--export-dynamic',
            '-o', str(work / 'harness'), str(harness), '-ldl', '-lpthread',
        ], check=True)
        run_env = dict(
            base_env,
            SAILDROID_STRICT_LINK='1',
            BIONIC_TRANSLATION_CONFIG_DIR=str(work / 'config'),
            SD_BUILD_PROP=str(prop_file),
        )
        subprocess.run([
            str(work / 'harness'),
            str(linker),
            str(libc_bio),
            str(pthread_bio),
            str(work),
            str(work / 'libhost_only.so'),
        ], env=run_env, check=True, timeout=30)


if __name__ == '__main__':
    main()
