#!/usr/bin/env python3
"""Check YUV extension discovery, GLSL preprocessing and cached GLES programs."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

MOCK_EGL = r'''
#include <stddef.h>
#ifdef TEST_HYBRIS
void *hybris_egl_interface;
#endif
static void *current;
void mock_set_current_context(void *value) { current = value; }
void *eglGetCurrentContext(void) { return current; }
void *eglGetProcAddress(const char *name) { (void)name; return 0; }
'''

MOCK_GLES = r'''
#include <stddef.h>
#include <string.h>
extern void *eglGetCurrentContext(void);
static int mode;
static char long_name[32768];
static char long_list[33000];
static const char *const lists[] = {
  "GL_EXT_YUV_target GL_OES_EGL_image_external GL_OES_EGL_image_external_essl3",
  "GL_OES_EGL_image_external GL_EXT_YUV_target GL_OES_EGL_image_external_essl3",
  "GL_OES_EGL_image_external GL_OES_EGL_image_external_essl3 GL_EXT_YUV_target",
  "GL_OES_EGL_image_external GL_OES_EGL_image_external_essl3"
};
void mock_set_mode(int value) {
  mode = value;
  if (mode == 4) {
    memset(long_name, 'x', sizeof(long_name) - 1);
    strcpy(long_list, long_name);
    strcat(long_list, " GL_EXT_YUV_target GL_EXT_YUV_target_extra");
  }
}
static int count(void) { return mode == 3 ? 2 : 3; }
static const char *item(unsigned index) {
  if (index >= (unsigned)count()) return 0;
  if (mode == 4) return index == 0 ? long_name : index == 1 ? "GL_EXT_YUV_target" : "GL_EXT_YUV_target_extra";
  if (mode == 0) return index == 0 ? "GL_EXT_YUV_target" : index == 1 ? "GL_OES_EGL_image_external" : "GL_OES_EGL_image_external_essl3";
  if (mode == 1) return index == 0 ? "GL_OES_EGL_image_external" : index == 1 ? "GL_EXT_YUV_target" : "GL_OES_EGL_image_external_essl3";
  if (mode == 2) return index == 0 ? "GL_OES_EGL_image_external" : index == 1 ? "GL_OES_EGL_image_external_essl3" : "GL_EXT_YUV_target";
  return index == 0 ? "GL_OES_EGL_image_external" : "GL_OES_EGL_image_external_essl3";
}
const unsigned char *glGetString(unsigned name) {
  if (!eglGetCurrentContext()) return 0;
  if (name == 0x1f03u) return (const unsigned char *)(mode == 4 ? long_list : lists[mode]);
  if (name == 0x1f02u) return (const unsigned char *)"OpenGL ES 3.2 Mesa fixture";
  return (const unsigned char *)"Mock GLES";
}
const unsigned char *glGetStringi(unsigned name, unsigned index) {
  if (!eglGetCurrentContext() || name != 0x1f03u) return 0;
  return (const unsigned char *)item(index);
}
void glGetIntegerv(unsigned name, int *value) {
  if (!eglGetCurrentContext() || !value) return;
  if (name == 0x821du) *value = count();
}
unsigned glGetError(void) { return 0; }
'''

HARNESS = r'''
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void *sym(const char *name) { void *p = dlsym(RTLD_DEFAULT, name); if (!p) { fprintf(stderr, "missing %s\n", name); exit(2); } return p; }
int main(void) {
  void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
  void *gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);
  if (!egl || !gles) return 3;
  void (*set_ctx)(void *) = dlsym(gles, "mock_set_current_context");
  void (*set_mode)(int) = dlsym(gles, "mock_set_mode");
  const unsigned char *(*get_string)(unsigned) = sym("bionic_glGetString");
  const unsigned char *(*get_string_i)(unsigned, unsigned) = sym("bionic_glGetStringi");
  void (*get_int)(unsigned, int *) = sym("bionic_glGetIntegerv");
  unsigned (*get_error)(void) = sym("bionic_glGetError");
  unsetenv("SAILDROID_ALLOW_GL_EXT_YUV_TARGET");
  if (!set_ctx || !set_mode) return 4;
  set_ctx((void *)1);
  for (int mode = 0; mode < 4; ++mode) {
    set_mode(mode);
    int count = -1; get_int(0x821du, &count);
    if (count != 2) { fprintf(stderr, "count mode %d = %d\n", mode, count); return 10; }
    const char *flat = (const char *)get_string(0x1f03u);
    if (!flat || strcmp(flat, "GL_OES_EGL_image_external GL_OES_EGL_image_external_essl3")) return 11;
    const char *expected[] = {"GL_OES_EGL_image_external", "GL_OES_EGL_image_external_essl3"};
    for (unsigned i = 0; i < 2; ++i) {
      const char *value = (const char *)get_string_i(0x1f03u, i);
      if (!value || strcmp(value, expected[i])) return 12;
    }
    if (get_string_i(0x1f03u, 2) || get_error() != 0x0501 || get_error()) return 13;
    if (get_string_i(0x1f03u, ~0u) || get_error() != 0x0501 || get_error()) return 14;
    setenv("SAILDROID_ALLOW_GL_EXT_YUV_TARGET", "1", 1);
    get_int(0x821du, &count);
    if (count != (mode == 3 ? 2 : 3)) return 15;
    if (mode != 3 && (!strstr((const char *)get_string(0x1f03u), "GL_EXT_YUV_target") ||
        strcmp((const char *)get_string_i(0x1f03u, mode), "GL_EXT_YUV_target"))) return 16;
    unsetenv("SAILDROID_ALLOW_GL_EXT_YUV_TARGET");
  }
  set_mode(4);
  const char *long_list = (const char *)get_string(0x1f03u);
  if (!long_list || strlen(long_list) != 32767 + strlen(" GL_EXT_YUV_target_extra") ||
      strcmp(long_list + 32767, " GL_EXT_YUV_target_extra")) return 17;
  if (strcmp((const char *)get_string_i(0x1f03u, 1), "GL_EXT_YUV_target_extra")) return 18;
  int hybris = dlsym(egl, "hybris_egl_interface") != NULL;
  const char *version = (const char *)get_string(0x1f02u);
  if (strcmp(version, hybris ? "OpenGL ES 3.2 Mesa fixture" : "OpenGL ES 3.2")) return 19;
  printf("GLES_YUV_FILTER=PASS|modes=5|allow=1|backend=%s\n", hybris ? "hybris" : "mesa");
  return 0;
}
'''

def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument('--sdcompat-so', type=Path, required=True)
    args = parser.parse_args()
    for hybris in (False, True):
        exercise(args.sdcompat_so.resolve(), hybris)
    exercise_compiler(args.sdcompat_so.resolve())


def exercise_compiler(library):
    tests = Path(__file__).resolve().parent
    cc = ['cc', '-O2', '-Wall', '-Wextra', '-Werror']
    with tempfile.TemporaryDirectory(prefix='sd-gles-compiler-') as temporary:
        work = Path(temporary)
        probe = work / 'probe'
        subprocess.run([*cc, tests / 'gles-yuv-filter.c', '-lEGL', '-ldl', '-o', probe], check=True)
        subprocess.run([*cc, '-shared', '-fPIC', tests / 'gles-yuv-shim.c', '-lEGL',
                        '-o', work / 'libGLESv2.so.2'], check=True)
        for shim in (False, True):
            env = dict(os.environ, LD_PRELOAD=str(library), LIBGL_ALWAYS_SOFTWARE='1',
                       EGL_PLATFORM='surfaceless', MESA_SHADER_CACHE_DISABLE='true')
            if shim:
                env['LD_LIBRARY_PATH'] = str(work)
            subprocess.run([probe, str(int(shim))], env=env, timeout=30, check=True)


def exercise(library, hybris):
    with tempfile.TemporaryDirectory(prefix='sd-gles-yuv-') as temporary:
        work = Path(temporary)
        mocks = work / 'mocks'; mocks.mkdir()
        for name, source, output, extra in (
            ('egl.c', MOCK_EGL, 'libEGL.so.1', ['-DTEST_HYBRIS'] if hybris else []),
            ('gles.c', MOCK_GLES, 'libGLESv2.so.2', ['-L', str(mocks), '-l:libEGL.so.1', f'-Wl,-rpath,{mocks}']),
        ):
            src = mocks / name
            src.write_text(source)
            subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-Wl,-soname,' + output, '-o', str(mocks / output), str(src), *extra], check=True)
        source = work / 'harness.c'; source.write_text(HARNESS)
        binary = work / 'harness'
        subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-Werror', str(source), '-ldl', '-o', str(binary)], check=True)
        env = dict(os.environ, LD_LIBRARY_PATH=str(mocks), LD_PRELOAD=str(library))
        result = subprocess.run([str(binary)], env=env, capture_output=True, text=True)
        if result.returncode:
            raise SystemExit(f"YUV filter fixture failed ({result.returncode}) {result.stdout}{result.stderr}")
        print(result.stdout.strip())

if __name__ == '__main__':
    main()
