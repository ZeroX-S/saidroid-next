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
        #    S4 (__system_property_find_nth), S5 (/proc/self/status bionic_open), and pre-M &__sF[0..2] FILE*
        #    wrappers + Bionic _chk ABI contract harness.
        (work / 'config').mkdir()
        (work / 'config' / 'bionic_translation.cfg').write_text('libc.so libc_bio.so.0\n')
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

        stdio_lib = work / 'stdio_sf_fixture.c'
        stdio_lib.write_text(r'''
#include <stddef.h>
#include <stdint.h>

typedef struct __sFILE_bionic {
    char __private[152];
} __attribute__((aligned(sizeof(void *)))) bionic_FILE;

extern bionic_FILE __sF[3];

extern int fputs(const char *, void *);
extern int fprintf(void *, const char *, ...);
extern size_t fwrite(const void *, size_t, size_t, void *);
extern size_t __fwrite_chk(const void *, size_t, size_t, void *, size_t);
extern int fputc(int, void *);
extern int fflush(void *);
extern int fileno(void *);
extern int feof(void *);
extern int ferror(void *);
extern void clearerr(void *);
extern void flockfile(void *);
extern int ftrylockfile(void *);
extern void funlockfile(void *);
extern char *fgets(char *, int, void *);
extern char *__fgets_chk(char *, int, void *, size_t);
extern size_t fread(void *, size_t, size_t, void *);
extern size_t __fread_chk(void *, size_t, size_t, void *, size_t);
extern int fscanf(void *, const char *, ...);
extern int ungetc(int, void *);
extern int fgetc(void *);
extern void *fopen64(const char *, const char *);
extern int fseeko(void *, long, int);
extern long ftello(void *);
extern int fseeko64(void *, long, int);
extern long ftello64(void *);
extern int fclose(void *);
extern int strcmp(const char *, const char *);

int exercise_bionic_sf_streams(const char *tmp_file) {
    void *in_fp = &__sF[0];
    void *out_fp = &__sF[1];
    void *err_fp = &__sF[2];

    if (fileno(in_fp) != 0 || fileno(out_fp) != 1 || fileno(err_fp) < 2)
        return -1;
    flockfile(err_fp);
    if (ftrylockfile(err_fp) != 0) {
        funlockfile(err_fp);
        return -2;
    }
    funlockfile(err_fp);
    funlockfile(err_fp);

    if (fputs("sf-fputs|", err_fp) < 0) return -3;
    if (fprintf(err_fp, "sf-fprintf-%d|", 28) <= 0) return -4;
    if (fwrite("sf-fwrite|", 1, 10, err_fp) != 10) return -5;
    if (__fwrite_chk("sf-fwchk|", 1, 9, err_fp, 32) != 9) return -6;
    if (fputc('!', err_fp) != '!') return -7;
    if (fflush(err_fp) != 0) return -8;
    clearerr(err_fp);
    if (feof(err_fp) != 0 || ferror(err_fp) != 0) return -9;

    char line[32] = {0};
    if (!fgets(line, sizeof(line), in_fp) || strcmp(line, "alpha\n") != 0)
        return -10;
    int a = 0, b = 0;
    if (fscanf(in_fp, "%d %d\n", &a, &b) != 2 || a != 17 || b != 25)
        return -11;
    char chk_line[16] = {0};
    if (!__fgets_chk(chk_line, 7, in_fp, sizeof(chk_line)) || strcmp(chk_line, "chkln\n") != 0)
        return -12;
    char rbuf[8] = {0};
    if (__fread_chk(rbuf, 1, 4, in_fp, sizeof(rbuf)) != 4 || strcmp(rbuf, "tail") != 0)
        return -13;
    if (ungetc('Z', in_fp) != 'Z' || fgetc(in_fp) != 'Z')
        return -14;

    void *tf = fopen64(tmp_file, "w+b");
    if (!tf) return -15;
    if (fputs("0123456789", tf) < 0) return -16;
    if (fflush(tf) != 0) return -17;
    if (fseeko(tf, 4, 0) != 0 || ftello(tf) != 4) return -18;
    if (fseeko64(tf, 7, 0) != 0 || ftello64(tf) != 7) return -19;
    char tail[4] = {0};
    if (fread(tail, 1, 3, tf) != 3 || strcmp(tail, "789") != 0) return -20;
    if (fclose(tf) != 0) return -21;

    return 0;
}
''')
        subprocess.run([
            'gcc', '-shared', '-fPIC', '-nostdlib', '-Wl,--hash-style=both',
            '-Wl,-z,relro', '-Wl,-z,separate-code', '-Wl,-soname,libstdio_sf_fixture.so',
            '-o', str(work / 'libstdio_sf_fixture.so'), str(stdio_lib),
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

    /* Pre-M Bionic &__sF[0..2] FILE* wrappers + Bionic _FORTIFY_SOURCE _chk ABI (XHS Gate 2) */
    assert(bdlsym(RTLD_DEFAULT, "fputs") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "fprintf") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "fscanf") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "fwprintf") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "fseeko") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "ftello") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "__fgets_chk") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "__fread_chk") != NULL);
    assert(bdlsym(RTLD_DEFAULT, "__fwrite_chk") != NULL);

    char stdio_path[1024], tmp_io_path[1024];
    snprintf(stdio_path, sizeof(stdio_path), "%s/libstdio_sf_fixture.so", argv[4]);
    snprintf(tmp_io_path, sizeof(tmp_io_path), "%s/stdio-tmp.bin", argv[4]);
    void *sh = bdlopen(stdio_path, RTLD_NOW);
    assert(sh != NULL);
    int (*exercise_sf)(const char *) = bdlsym(sh, "exercise_bionic_sf_streams");
    assert(exercise_sf != NULL);

    int in_pipe[2], err_pipe[2];
    assert(pipe(in_pipe) == 0);
    assert(pipe(err_pipe) == 0);
    const char *in_payload = "alpha\n17 25\nchkln\ntail";
    assert(write(in_pipe[1], in_payload, strlen(in_payload)) == (ssize_t)strlen(in_payload));
    close(in_pipe[1]);

    fflush(NULL);
    int saved_in = dup(STDIN_FILENO);
    int saved_err = dup(STDERR_FILENO);
    assert(saved_in >= 0 && saved_err >= 0);
    assert(dup2(in_pipe[0], STDIN_FILENO) == STDIN_FILENO);
    assert(dup2(err_pipe[1], STDERR_FILENO) == STDERR_FILENO);
    close(in_pipe[0]);
    close(err_pipe[1]);

    int sf_rc = exercise_sf(tmp_io_path);

    fflush(stderr);
    assert(dup2(saved_in, STDIN_FILENO) == STDIN_FILENO);
    assert(dup2(saved_err, STDERR_FILENO) == STDERR_FILENO);
    close(saved_in);
    close(saved_err);

    if (sf_rc != 0) {
        fprintf(stderr, "exercise_bionic_sf_streams failed: %d\n", sf_rc);
        assert(sf_rc == 0);
    }
    char err_captured[256] = {0};
    ssize_t err_n = read(err_pipe[0], err_captured, sizeof(err_captured) - 1);
    close(err_pipe[0]);
    assert(err_n > 0);
    assert(strcmp(err_captured, "sf-fputs|sf-fprintf-28|sf-fwrite|sf-fwchk|!") == 0);
    assert(bdlclose(sh) == 0);

    puts("BIONIC_COMPAT_CONTRACT=PASS|s2_phdr_tls_noload_obj_pthread=ok|s4_prop_nth=ok|s5_proc_status_open=ok|sf_stdio_chk=ok");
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

        # 3. Multi-threaded lazy static mutex initialization race + post-fork deadlock regression.
        subprocess.run([
            'gcc', '-O2', '-Wall', '-Wextra',
            '-o', str(work / 'mutex-static-init'),
            str(REPO / 'native/compat/tests/mutex-static-init.c'),
            '-ldl', '-lpthread',
        ], check=True)
        subprocess.run([str(work / 'mutex-static-init'), str(pthread_bio)],
                       env=run_env, check=True, timeout=30)

        fork_stress = work / 'mutex-fork-stress.c'
        fork_stress.write_text(r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int (*lock_guest)(void *);
static int (*unlock_guest)(void *);
static int (*destroy_guest)(void *);
static atomic_int stop_flag;
static uint64_t hot_mutex[5];

static void *hammer_lazy_and_hot(void *arg) {
    (void)arg;
    while (!atomic_load_explicit(&stop_flag, memory_order_relaxed)) {
        uint64_t fresh[5];
        memset(fresh, 0, sizeof(fresh));
        assert(lock_guest(fresh) == 0);
        assert(unlock_guest(fresh) == 0);
        assert(destroy_guest(fresh) == 0);

        assert(lock_guest(hot_mutex) == 0);
        assert(unlock_guest(hot_mutex) == 0);
    }
    return NULL;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    assert(lib != NULL);
    lock_guest = dlsym(lib, "bionic_pthread_mutex_lock");
    unlock_guest = dlsym(lib, "bionic_pthread_mutex_unlock");
    destroy_guest = dlsym(lib, "bionic_pthread_mutex_destroy");
    assert(lock_guest && unlock_guest && destroy_guest);

    int (*init_guest)(void *, void *) = dlsym(lib, "bionic_pthread_mutex_init");
    int (*rw_rdlock)(void *) = dlsym(lib, "bionic_pthread_rwlock_rdlock");
    int (*rw_unlock)(void *) = dlsym(lib, "bionic_pthread_rwlock_unlock");
    int (*rw_destroy)(void *) = dlsym(lib, "bionic_pthread_rwlock_destroy");
    int (*cond_sig)(void *) = dlsym(lib, "bionic_pthread_cond_signal");
    int (*cond_destroy)(void *) = dlsym(lib, "bionic_pthread_cond_destroy");
    int (*sem_post_g)(void *) = dlsym(lib, "bionic_sem_post");
    int (*sem_wait_g)(void *) = dlsym(lib, "bionic_sem_wait");
    int (*sem_destroy_g)(void *) = dlsym(lib, "bionic_sem_destroy");
    assert(init_guest && rw_rdlock && rw_unlock && rw_destroy &&
           cond_sig && cond_destroy && sem_post_g && sem_wait_g && sem_destroy_g);

    /* Verify 4-byte-aligned (non-8-byte-aligned) Bionic primitives never SIGBUS on ARM64 */
    struct { uint32_t pad; uint32_t m[10]; uint32_t c[12]; uint32_t r[14]; uint32_t s[4]; } unaligned;
    memset(&unaligned, 0, sizeof(unaligned));
    assert((((uintptr_t)unaligned.m) & 7) == 4);
    assert(lock_guest(unaligned.m) == 0 && unlock_guest(unaligned.m) == 0 && destroy_guest(unaligned.m) == 0);
    assert(init_guest(unaligned.m, NULL) == 0 && lock_guest(unaligned.m) == 0 && unlock_guest(unaligned.m) == 0 && destroy_guest(unaligned.m) == 0);
    assert(cond_sig(unaligned.c) == 0 && cond_destroy(unaligned.c) == 0);
    assert(rw_rdlock(unaligned.r) == 0 && rw_unlock(unaligned.r) == 0 && rw_destroy(unaligned.r) == 0);
    assert(sem_post_g(unaligned.s) == 0 && sem_wait_g(unaligned.s) == 0 && sem_destroy_g(unaligned.s) == 0);

    memset(hot_mutex, 0, sizeof(hot_mutex));
    assert(lock_guest(hot_mutex) == 0);
    assert(unlock_guest(hot_mutex) == 0);

    pthread_t workers[4];
    for (int i = 0; i < 4; i++)
        assert(pthread_create(&workers[i], NULL, hammer_lazy_and_hot, NULL) == 0);

    for (int round = 0; round < 32; round++) {
        uint64_t child_hot[5];
        memset(child_hot, 0, sizeof(child_hot));
        assert(lock_guest(child_hot) == 0);
        assert(unlock_guest(child_hot) == 0);

        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            alarm(3);
            /* Fast path on already-initialized mutex */
            if (lock_guest(child_hot) != 0 || unlock_guest(child_hot) != 0)
                _exit(11);
            /* Slow path acquiring static_init_guard on fresh static mutex */
            uint64_t child_fresh[5];
            memset(child_fresh, 0, sizeof(child_fresh));
            if (lock_guest(child_fresh) != 0 || unlock_guest(child_fresh) != 0 ||
                destroy_guest(child_fresh) != 0)
                _exit(12);
            _exit(0);
        }
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert(destroy_guest(child_hot) == 0);
    }

    atomic_store_explicit(&stop_flag, 1, memory_order_relaxed);
    for (int i = 0; i < 4; i++)
        pthread_join(workers[i], NULL);
    assert(destroy_guest(hot_mutex) == 0);
    puts("MUTEX_FORK_STRESS=passed|rounds=32");
    return 0;
}
''')
        subprocess.run([
            'gcc', '-O2', '-Wall', '-Wextra',
            '-o', str(work / 'mutex-fork-stress'), str(fork_stress),
            '-ldl', '-lpthread',
        ], check=True)
        subprocess.run([str(work / 'mutex-fork-stress'), str(pthread_bio)],
                       env=run_env, check=True, timeout=30)


if __name__ == '__main__':
    main()
