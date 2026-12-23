#!/usr/bin/env python3
"""Exercise the shipped EGL producer path with software GLES and an EGLImage consumer."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


# Supply only the window-system boundary. Real GLES performs the uploads, draws,
# image export/import and readback. No host window, display server or GPU needed.
SHIM = r'''
#include <assert.h>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <stdlib.h>
#include <string.h>
static void *driver(const char *name) {
    static void *egl;
    if (!egl) egl = dlopen(getenv("TEST_EGL"), RTLD_NOW | RTLD_LOCAL);
    assert(egl);
    void *fn = dlsym(egl, name);
    if (fn) return fn;
    PFNEGLGETPROCADDRESSPROC proc = dlsym(egl, "eglGetProcAddress");
    return (void *)proc(name);
}
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) {
    return driver(name);
}
static EGLSurface create(EGLDisplay d, EGLConfig cfg, EGLNativeWindowType w, const EGLint *attrs) {
    assert(w && !attrs);
    EGLint dimensions[] = { EGL_WIDTH, 8, EGL_HEIGHT, 4, EGL_NONE };
    return ((PFNEGLCREATEPBUFFERSURFACEPROC)driver("eglCreatePbufferSurface"))(d, cfg, dimensions);
}
static void *symbol(const char *name) {
    if (!strcmp(name, "eglCreateWindowSurface")) return create;
    return driver(name);
}
struct { void *(*symbol)(const char *); } hybris_egl_interface = { symbol };
'''

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--libdir', type=Path, required=True)
    lib = parser.parse_args().libdir.resolve()
    with tempfile.TemporaryDirectory(prefix='sd-egl-producer-') as temporary:
        work = Path(temporary)
        shim = work / 'egl.c'
        shim.write_text(SHIM)
        cc = ['cc', '-O2', '-Wall', '-Wextra', '-Werror']
        subprocess.run([*cc, '-shared', '-fPIC', shim, '-ldl', '-o', work / 'libEGL.so.1'], check=True)
        source = Path(__file__).with_name('egl-producer.c')
        subprocess.run([*cc, source, '-ldl', '-lm', '-o', work / 'probe'], check=True)
        real = subprocess.check_output(['cc', '-print-file-name=libEGL.so.1'], text=True).strip()
        env = dict(os.environ, LD_LIBRARY_PATH=str(work), TEST_EGL=str(Path(real).resolve(strict=True)),
                   LD_PRELOAD=f'{lib}/libsdcompat.so:{lib}/libsdtexture-host.so',
                   LIBGL_ALWAYS_SOFTWARE='1', EGL_PLATFORM='surfaceless', SAILDROID_HWUI='0')
        env.pop('SAILDROID_ALLOW_GL_EXT_YUV_TARGET', None)
        for version, alpha in ((2, 0), (2, 8), (3, 0), (3, 8)):
            subprocess.run([work / 'probe', str(version), str(alpha)], env=env, timeout=20, check=True)


if __name__ == '__main__':
    main()
