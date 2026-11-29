#!/usr/bin/env python3
"""Verify bionic_gl* / bionic_eglGetProcAddress suppress calls without a current EGL context."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[3]

MOCK_EGL_C = r'''
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local void *g_current_ctx = NULL;
static int g_ext_image_calls = 0;

void mock_set_current_context(void *ctx) {
    g_current_ctx = ctx;
}

void *eglGetCurrentContext(void) {
    return g_current_ctx;
}

int mock_get_ext_image_calls(void) {
    return g_ext_image_calls;
}

static void mock_glEGLImageTargetTexture2DOES(unsigned target, void *image) {
    (void)target;
    (void)image;
    if (!g_current_ctx) abort();
    g_ext_image_calls++;
}

void *eglGetProcAddress(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "glEGLImageTargetTexture2DOES") == 0) {
        return (void *)mock_glEGLImageTargetTexture2DOES;
    }
    return NULL;
}
'''

MOCK_GLES_C = r'''
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

extern void *eglGetCurrentContext(void);

static int g_driver_calls = 0;
static unsigned g_last_deleted_tex = 0;

int mock_get_driver_calls(void) {
    return g_driver_calls;
}

unsigned mock_get_last_deleted_tex(void) {
    return g_last_deleted_tex;
}

static void require_ctx(void) {
    if (!eglGetCurrentContext()) {
        abort();
    }
    g_driver_calls++;
}

void glDeleteTextures(int n, const unsigned *textures) {
    require_ctx();
    if (n > 0 && textures) {
        g_last_deleted_tex = textures[0];
    }
}

unsigned glGetError(void) {
    require_ctx();
    return 0x0500u; /* GL_INVALID_ENUM */
}

const unsigned char *glGetString(unsigned name) {
    require_ctx();
    (void)name;
    return (const unsigned char *)"MockAdreno";
}

int glGetUniformLocation(unsigned program, const char *name) {
    require_ctx();
    (void)program;
    (void)name;
    return 13;
}

int glGetAttribLocation(unsigned program, const char *name) {
    require_ctx();
    (void)program;
    (void)name;
    return 5;
}

unsigned glGetUniformBlockIndex(unsigned program, const char *name) {
    require_ctx();
    (void)program;
    (void)name;
    return 3u;
}

unsigned glClientWaitSync(void *sync, unsigned flags, uint64_t timeout) {
    require_ctx();
    (void)sync;
    (void)flags;
    (void)timeout;
    return 0x911Au; /* GL_ALREADY_SIGNALED */
}

void *glFenceSync(unsigned condition, unsigned flags) {
    require_ctx();
    (void)condition;
    (void)flags;
    return (void *)(uintptr_t)0x51a0;
}

unsigned char glIsTexture(unsigned texture) {
    require_ctx();
    return texture == 42u ? 1u : 0u;
}

void glDrawArrays(unsigned mode, int first, int count) {
    require_ctx();
    (void)mode;
    (void)first;
    (void)count;
}
'''

HARNESS_C = r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *must_sym(const char *name) {
    void *sym = dlsym(RTLD_DEFAULT, name);
    if (!sym) {
        fprintf(stderr, "FAIL missing symbol: %s\n", name);
        exit(2);
    }
    return sym;
}

int main(void) {
    void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);
    if (!egl || !gles) {
        fprintf(stderr, "FAIL dlopen mocks: %s\n", dlerror());
        return 3;
    }

    void (*set_ctx)(void *) = dlsym(egl, "mock_set_current_context");
    int (*get_ext_calls)(void) = dlsym(egl, "mock_get_ext_image_calls");
    int (*get_driver_calls)(void) = dlsym(gles, "mock_get_driver_calls");
    unsigned (*get_last_tex)(void) = dlsym(gles, "mock_get_last_deleted_tex");
    if (!set_ctx || !get_ext_calls || !get_driver_calls || !get_last_tex) {
        fprintf(stderr, "FAIL missing mock helpers\n");
        return 4;
    }

    void (*b_del_tex)(int, const unsigned *) = must_sym("bionic_glDeleteTextures");
    unsigned (*b_get_err)(void) = must_sym("bionic_glGetError");
    const unsigned char *(*b_get_str)(unsigned) = must_sym("bionic_glGetString");
    int (*b_get_unif)(unsigned, const char *) = must_sym("bionic_glGetUniformLocation");
    int (*b_get_attr)(unsigned, const char *) = must_sym("bionic_glGetAttribLocation");
    unsigned (*b_get_ubo)(unsigned, const char *) = must_sym("bionic_glGetUniformBlockIndex");
    unsigned (*b_wait_sync)(void *, unsigned, uint64_t) = must_sym("bionic_glClientWaitSync");
    void *(*b_fence_sync)(unsigned, unsigned) = must_sym("bionic_glFenceSync");
    unsigned char (*b_is_tex)(unsigned) = must_sym("bionic_glIsTexture");
    void (*b_draw_arrays)(unsigned, int, int) = must_sym("bionic_glDrawArrays");
    void *(*b_get_proc)(const char *) = must_sym("bionic_eglGetProcAddress");

    /* 1. No current EGL context: every GLES entry must be a safe AOSP no-op and never hit the driver. */
    set_ctx(NULL);
    unsigned tex = 42u;
    b_del_tex(1, &tex);
    if (b_get_err() != 0u) { fprintf(stderr, "FAIL no-ctx glGetError\n"); return 10; }
    if (b_get_str(0x1f01u) != NULL) { fprintf(stderr, "FAIL no-ctx glGetString\n"); return 11; }
    if (b_get_unif(1u, "u") != -1) { fprintf(stderr, "FAIL no-ctx glGetUniformLocation\n"); return 12; }
    if (b_get_attr(1u, "a") != -1) { fprintf(stderr, "FAIL no-ctx glGetAttribLocation\n"); return 13; }
    if (b_get_ubo(1u, "b") != 0xFFFFFFFFu) { fprintf(stderr, "FAIL no-ctx glGetUniformBlockIndex\n"); return 14; }
    if (b_wait_sync(NULL, 0u, 0u) != 0x911Du) { fprintf(stderr, "FAIL no-ctx glClientWaitSync\n"); return 15; }
    if (b_fence_sync(0x9117u, 0u) != NULL) { fprintf(stderr, "FAIL no-ctx glFenceSync\n"); return 16; }
    if (b_is_tex(42u) != 0u) { fprintf(stderr, "FAIL no-ctx glIsTexture\n"); return 17; }
    b_draw_arrays(4u, 0, 3);

    void (*proc_del_tex)(int, const unsigned *) = b_get_proc("glDeleteTextures");
    if ((void *)proc_del_tex != (void *)b_del_tex) {
        fprintf(stderr, "FAIL eglGetProcAddress(glDeleteTextures) did not return guarded wrapper\n");
        return 18;
    }
    proc_del_tex(1, &tex);

    void (*proc_ext_img)(unsigned, void *) = b_get_proc("glEGLImageTargetTexture2DOES");
    if (!proc_ext_img) {
        fprintf(stderr, "FAIL eglGetProcAddress(glEGLImageTargetTexture2DOES) returned NULL\n");
        return 19;
    }
    proc_ext_img(0x0DE1u, (void *)(uintptr_t)0xbeef);

    /* Unsupported extension must remain NULL for callers that probe availability. */
    if (b_get_proc("glTexStorage1DEXT") != NULL) {
        fprintf(stderr, "FAIL unsupported extension glTexStorage1DEXT returned non-NULL\n");
        return 20;
    }

    /* Extra calls to verify stderr rate limit stays capped at 8. */
    for (int i = 0; i < 6; i++) {
        b_del_tex(1, &tex);
    }

    if (get_driver_calls() != 0 || get_ext_calls() != 0) {
        fprintf(stderr, "FAIL driver was invoked without context: driver=%d ext=%d\n",
                get_driver_calls(), get_ext_calls());
        return 21;
    }

    /* 2. Active EGL context: every GLES entry must forward to the host driver with exact values. */
    set_ctx((void *)(uintptr_t)0xc0ffee);
    b_del_tex(1, &tex);
    if (get_last_tex() != 42u) { fprintf(stderr, "FAIL with-ctx glDeleteTextures arg\n"); return 30; }
    if (b_get_err() != 0x0500u) { fprintf(stderr, "FAIL with-ctx glGetError\n"); return 31; }
    const unsigned char *renderer = b_get_str(0x1f01u);
    if (!renderer || strcmp((const char *)renderer, "MockAdreno") != 0) {
        fprintf(stderr, "FAIL with-ctx glGetString\n");
        return 32;
    }
    if (b_get_unif(7u, "u_mvp") != 13) { fprintf(stderr, "FAIL with-ctx glGetUniformLocation\n"); return 33; }
    if (b_get_attr(7u, "a_pos") != 5) { fprintf(stderr, "FAIL with-ctx glGetAttribLocation\n"); return 34; }
    if (b_get_ubo(7u, "ubo") != 3u) { fprintf(stderr, "FAIL with-ctx glGetUniformBlockIndex\n"); return 35; }
    if (b_wait_sync((void *)(uintptr_t)0x1234, 1u, 99u) != 0x911Au) {
        fprintf(stderr, "FAIL with-ctx glClientWaitSync\n");
        return 36;
    }
    if (b_fence_sync(0x9117u, 0u) != (void *)(uintptr_t)0x51a0) {
        fprintf(stderr, "FAIL with-ctx glFenceSync\n");
        return 37;
    }
    if (b_is_tex(42u) != 1u) { fprintf(stderr, "FAIL with-ctx glIsTexture\n"); return 38; }
    b_draw_arrays(4u, 0, 3);
    proc_ext_img(0x0DE1u, (void *)(uintptr_t)0xbeef);

    int calls_with_ctx = get_driver_calls();
    if (calls_with_ctx != 10 || get_ext_calls() != 1) {
        fprintf(stderr, "FAIL with-ctx call counts: driver=%d ext=%d\n",
                calls_with_ctx, get_ext_calls());
        return 39;
    }

    /* 3. Context detached again: calls must once again be suppressed without crashing. */
    set_ctx(NULL);
    b_del_tex(1, &tex);
    proc_ext_img(0x0DE1u, (void *)(uintptr_t)0xbeef);
    if (get_driver_calls() != calls_with_ctx || get_ext_calls() != 1) {
        fprintf(stderr, "FAIL post-detach driver invoked: driver=%d ext=%d\n",
                get_driver_calls(), get_ext_calls());
        return 40;
    }

    printf("GLES_NO_CONTEXT_GUARD=PASS|driver_calls=%d|ext_calls=%d\n",
           calls_with_ctx, get_ext_calls());
    return 0;
}
'''


def build_egl_compat(build_dir: Path) -> Path:
    so_path = build_dir / 'libsdcompat-egl-test.so'
    subprocess.run(
        [
            'gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
            '-o', str(so_path),
            str(REPO / 'native/compat/runtime-egl-host.c'),
            '-ldl', '-lpthread',
        ],
        check=True,
    )
    return so_path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdcompat-so', type=Path)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='sd-gles-no-ctx-') as tmp:
        work = Path(tmp)
        sdcompat = args.sdcompat_so.resolve() if args.sdcompat_so else build_egl_compat(work)
        if not sdcompat.is_file():
            raise SystemExit(f'Missing libsdcompat.so: {sdcompat}')

        mock_dir = work / 'mocks'
        mock_dir.mkdir()

        mock_egl_src = mock_dir / 'mock_egl.c'
        mock_egl_so = mock_dir / 'libEGL.so.1'
        mock_egl_src.write_text(MOCK_EGL_C, encoding='utf-8')
        subprocess.run(
            ['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
             '-Wl,-soname,libEGL.so.1', '-o', str(mock_egl_so), str(mock_egl_src)],
            check=True,
        )

        mock_gles_src = mock_dir / 'mock_gles.c'
        mock_gles_so = mock_dir / 'libGLESv2.so.2'
        mock_gles_src.write_text(MOCK_GLES_C, encoding='utf-8')
        subprocess.run(
            ['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
             '-Wl,-soname,libGLESv2.so.2', '-o', str(mock_gles_so), str(mock_gles_src),
             f'-L{mock_dir}', '-l:libEGL.so.1', f'-Wl,-rpath,{mock_dir}'],
            check=True,
        )

        harness_src = work / 'gles_guard_harness.c'
        harness_bin = work / 'gles_guard_harness'
        harness_src.write_text(HARNESS_C, encoding='utf-8')
        subprocess.run(
            ['gcc', '-O2', '-Wall', '-Wextra', '-Werror',
             str(harness_src), '-o', str(harness_bin), '-ldl'],
            check=True,
        )

        env = dict(
            os.environ,
            LD_LIBRARY_PATH=f'{mock_dir}:' + os.environ.get('LD_LIBRARY_PATH', ''),
            LD_PRELOAD=str(sdcompat),
        )
        res = subprocess.run([str(harness_bin)], env=env, capture_output=True, text=True)
        if res.returncode != 0 or 'GLES_NO_CONTEXT_GUARD=PASS' not in res.stdout:
            raise SystemExit(
                f'gles-no-context guard check failed rc={res.returncode}\n'
                f'stdout:\n{res.stdout}\nstderr:\n{res.stderr}'
            )

        log_lines = [line for line in res.stderr.splitlines() if 'SDGLES=no_current_context|' in line]
        if len(log_lines) != 8:
            raise SystemExit(
                f'Expected exactly 8 rate-limited SDGLES=no_current_context logs, got {len(log_lines)}\n'
                f'stderr:\n{res.stderr}'
            )

        print(f'{res.stdout.strip()}|rate_limited_logs={len(log_lines)}', flush=True)


if __name__ == '__main__':
    main()
