#!/usr/bin/env python3
"""Check timestamp dispatch with mock EGL drivers and a packaged API 28 BufferQueue."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
CC = ['gcc', '-O2', '-Wall', '-Wextra', '-Werror', '-DEGL_NO_PLATFORM_SPECIFIC_TYPES',
      '-DEGL_EGLEXT_PROTOTYPES']
SHARED = [*CC, '-shared', '-fPIC']
QUERY = '_ZNK7android7Surface30querySupportedTimestampsLockedEv'
ENABLE = '_ZN7android7Surface21enableFrameTimestampsEb'

VENDOR = r"""
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

const char *eglQueryString(EGLDisplay d, EGLint name) {
    if (name != EGL_EXTENSIONS) return "mock";
    return d ? "EGL_ANDROID_get_frame_timestamps EGL_ANDROID_presentation_time "
               "EGL_ANDROID_image_native_buffer EGL_ANDROID_get_native_client_buffer "
               "EGL_KHR_image_base EGL_ANDROID_get_frame_timestamps_extra"
             : "EGL_KHR_image_base EGL_ANDROID_get_frame_timestamps EGL_ANDROID_presentation_time";
}
EGLint eglGetError(void) { return EGL_SUCCESS; }
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) {
    return dlsym(RTLD_DEFAULT, name);
}
EGLBoolean eglGetCompositorTimingSupportedANDROID(EGLDisplay, EGLSurface, EGLint) { abort(); }
EGLBoolean eglGetFrameTimestampSupportedANDROID(EGLDisplay, EGLSurface, EGLint) { abort(); }
EGLBoolean eglGetNextFrameIdANDROID(EGLDisplay, EGLSurface, EGLuint64KHR *) { abort(); }
EGLBoolean eglGetCompositorTimingANDROID(EGLDisplay, EGLSurface, EGLint, const EGLint *,
                                        EGLnsecsANDROID *) { abort(); }
EGLBoolean eglGetFrameTimestampsANDROID(EGLDisplay, EGLSurface, EGLuint64KHR, EGLint,
                                       const EGLint *, EGLnsecsANDROID *) { abort(); }

EGLBoolean eglSurfaceAttrib(EGLDisplay, EGLSurface, EGLint attr, EGLint) {
    if (attr == EGL_TIMESTAMPS_ANDROID) abort();
    return EGL_TRUE;
}
EGLBoolean eglQuerySurface(EGLDisplay, EGLSurface, EGLint attr, EGLint *value) {
    if (attr == EGL_TIMESTAMPS_ANDROID) abort();
    if (attr == EGL_BUFFER_AGE_EXT) {
        *value = 2;
        return EGL_TRUE;
    }
    *value = 64;
    return EGL_TRUE;
}
EGLBoolean eglGetConfigAttrib(EGLDisplay, EGLConfig, EGLint, EGLint *value) {
    *value = 8;
    return EGL_TRUE;
}
EGLSurface eglCreateWindowSurface(EGLDisplay, EGLConfig, EGLNativeWindowType win, const EGLint *) {
    return (EGLSurface)win;
}
EGLBoolean eglSwapInterval(EGLDisplay, EGLint) { return EGL_TRUE; }
EGLBoolean eglSwapBuffers(EGLDisplay, EGLSurface) { return EGL_TRUE; }
EGLSurface eglCreatePbufferSurface(EGLDisplay d, EGLConfig, const EGLint *) { return d; }
EGLBoolean eglDestroySurface(EGLDisplay, EGLSurface) { return EGL_TRUE; }

#if HYBRIS
static EGLBoolean texture_query(EGLDisplay, EGLSurface, EGLint attr, EGLint *value) {
    if (attr == EGL_TIMESTAMPS_ANDROID) abort();
    *value = 96;
    return EGL_TRUE;
}
static void *vendor_lookup(const char *name) {
    if (!strcmp(name, "eglQuerySurface")) return texture_query;
    return dlsym(RTLD_DEFAULT, name);
}
struct { void *(*symbol)(const char *); } hybris_egl_interface = {vendor_lookup};
void *sd_texture_egl_create_window(void *, void *, void *window, const int *) { return window; }
#endif
#if NATIVE_IMAGE
int sd_texture_native_image(void *buffer) { return buffer != NULL; }
#endif
"""


def check_libgui(work, root, probe):
    lib = root / 'lib'
    guest = root / 'android-libs'
    # Keep mock EGL out of the guest search path. Register the fixture's
    # directory so bionic_dlopen handles it without falling back to glibc.
    work.mkdir()
    relocs = subprocess.check_output(['readelf', '-Wr', guest / 'libgui.so'], text=True)
    slots = {}
    for line in relocs.splitlines():
        if 'R_AARCH64_JUMP_SLOT' in line:
            fields = line.split()
            slots[fields[4]] = fields[0]
    subprocess.run([*SHARED, '-DGUEST_IMPORTS', '-nostdlib', '-Wl,--hash-style=both',
                    HERE / 'egl-frame-timestamps.c', '-o', work / 'timestamp-imports.so'], check=True)
    preload = ['libsdtexture-host.so', 'libsdcompat.so', 'libpthread_bio.so.0',
               'linker/libdl_bio.so.0', 'libc_bio.so.0', 'libsdbridge.so']
    env = dict(os.environ, ANDROID_ROOT=str(root), ANDROID_DATA=str(work),
               LD_PRELOAD=':'.join(str(lib / name) for name in preload) + ':libresolv.so.2',
               LD_LIBRARY_PATH=str(lib), BIONIC_LD_LIBRARY_PATH=f'{work}:{guest}',
               BIONIC_TRANSLATION_CONFIG_DIR=str(root / 'linker-config'), SAILDROID_STRICT_LINK='1')
    subprocess.run([probe, slots[QUERY], 'bionic_' + QUERY, slots[ENABLE], 'bionic_' + ENABLE],
                   env=env, cwd=work, check=True, timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument('--sdcompat-so', type=Path)
    source.add_argument('--runtime-root', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='sd-egl-timestamps-') as tmp:
        work = Path(tmp)
        if args.runtime_root:
            compat = args.runtime_root.resolve() / 'lib/libsdcompat.so'
        elif args.sdcompat_so:
            compat = args.sdcompat_so.resolve()
        else:
            compat = work / 'libsdcompat.so'
            subprocess.run([*SHARED, HERE.parent / 'runtime-egl-host.c', '-o', compat,
                            '-ldl', '-pthread'], check=True)
        probe = work / 'probe'
        subprocess.run([*CC, HERE / 'egl-frame-timestamps.c', compat, '-ldl', '-o', probe], check=True)
        # New process for each combination because EGL and bridge symbols are cached.
        for hybris in (0, 1):
            for native in (0, 1):
                subprocess.run([*SHARED, f'-DHYBRIS={hybris}', f'-DNATIVE_IMAGE={native}',
                                '-Wl,-soname,libEGL.so.1', '-x', 'c', '-', '-ldl',
                                '-o', work / 'libEGL.so.1'], input=VENDOR, text=True, check=True)
                env = dict(os.environ, LD_LIBRARY_PATH=f'{work}:{compat.parent}')
                env.pop('SAILDROID_ENABLE_HYBRIS_BUFFER_AGE', None)
                env.pop('SAILDROID_DISABLE_BUFFER_AGE', None)
                subprocess.run([probe, str(hybris), str(native)], cwd=work, env=env,
                               check=True, timeout=5)
                if hybris and native:
                    env_opt = dict(env, SAILDROID_ENABLE_HYBRIS_BUFFER_AGE='1')
                    subprocess.run([probe, str(hybris), str(native)], cwd=work, env=env_opt,
                                   check=True, timeout=5)
        if args.runtime_root:
            check_libgui(work / 'guest', args.runtime_root.resolve(), probe)


if __name__ == '__main__':
    main()
