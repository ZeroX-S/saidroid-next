#!/usr/bin/env python3
"""Verify Mesa GL/EGL string normalization, board/platform property sync, and Mesa /proc/self/maps filtering."""
from pathlib import Path
import ctypes
import os
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[3]

MOCK_EGL_MESA_C = r'''
#include <stddef.h>
#include <string.h>

static void *g_ctx = (void *)0x1234;
void *eglGetCurrentContext(void) { return g_ctx; }
void *eglGetProcAddress(const char *name) { (void)name; return NULL; }
const char *eglQueryString(void *dpy, int name) {
    (void)dpy;
    if (name == 0x3053) return "Mesa Project";
    if (name == 0x3055) return "EGL_KHR_image_base EGL_KHR_fence_sync";
    return "1.5";
}
'''

MOCK_GLES_MESA_C = r'''
#include <stddef.h>
const unsigned char *glGetString(unsigned name) {
    switch (name) {
        case 0x1F00: return (const unsigned char *)"Mesa";
        case 0x1F01: return (const unsigned char *)"zink Vulkan 1.4(Turnip Adreno (TM) Sample (MESA_TURNIP))";
        case 0x1F02: return (const unsigned char *)"OpenGL ES 3.2 Mesa 26.1.0";
        case 0x8B8C: return (const unsigned char *)"OpenGL ES GLSL ES 3.20 Mesa 26.1.0";
        case 0x1F03: return (const unsigned char *)"GL_OES_EGL_image";
        default: return NULL;
    }
}
'''

HARNESS_GL_C = r'''
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); return 3; }
    typedef const unsigned char *(*getstr_fn)(unsigned);
    typedef const char *(*eglq_fn)(void *, int);
    getstr_fn b_glGetString = (getstr_fn)dlsym(h, "bionic_glGetString");
    eglq_fn b_eglQueryString = (eglq_fn)dlsym(h, "bionic_eglQueryString");
    if (!b_glGetString || !b_eglQueryString) return 4;

    const char *v = (const char *)b_glGetString(0x1F00);
    const char *r = (const char *)b_glGetString(0x1F01);
    const char *ver = (const char *)b_glGetString(0x1F02);
    const char *glsl = (const char *)b_glGetString(0x8B8C);
    const char *ext = (const char *)b_glGetString(0x1F03);
    const char *ev = b_eglQueryString((void *)1, 0x3053);

    if (!v || strcmp(v, "Qualcomm") != 0) { fprintf(stderr, "FAIL vendor=%s\n", v ? v : "NULL"); return 10; }
    if (!r || strcmp(r, "Adreno (TM) Sample") != 0) { fprintf(stderr, "FAIL renderer=%s\n", r ? r : "NULL"); return 11; }
    if (!ver || strcmp(ver, "OpenGL ES 3.2 V@0615.0") != 0) { fprintf(stderr, "FAIL version=%s\n", ver ? ver : "NULL"); return 12; }
    if (!glsl || strcmp(glsl, "OpenGL ES GLSL ES 3.20") != 0) { fprintf(stderr, "FAIL glsl=%s\n", glsl ? glsl : "NULL"); return 13; }
    if (!ext || strcmp(ext, "GL_OES_EGL_image") != 0) { fprintf(stderr, "FAIL ext=%s\n", ext ? ext : "NULL"); return 14; }
    if (!ev || strcmp(ev, "Android") != 0) { fprintf(stderr, "FAIL egl_vendor=%s\n", ev ? ev : "NULL"); return 15; }
    printf("MESA_GL_NORM=PASS|vendor=%s|renderer=%s|version=%s|egl_vendor=%s\n", v, r, ver, ev);
    return 0;
}
'''

PRIVATE_PROPS_C = r'''
#include <string.h>
struct kv { char k[64]; char v[92]; };
static struct kv g_store[128];
static int g_count = 0;

void reset_props(void) { g_count = 0; }

int bionic___system_property_set(const char *k, const char *v) {
    for (int i = 0; i < g_count; ++i) {
        if (!strcmp(g_store[i].k, k)) {
            strncpy(g_store[i].v, v, 91); g_store[i].v[91] = '\0';
            return 0;
        }
    }
    if (g_count >= 128) return -1;
    strncpy(g_store[g_count].k, k, 63); g_store[g_count].k[63] = '\0';
    strncpy(g_store[g_count].v, v, 91); g_store[g_count].v[91] = '\0';
    g_count++;
    return 0;
}

int bionic___system_property_get(const char *k, char *out) {
    for (int i = 0; i < g_count; ++i) {
        if (!strcmp(g_store[i].k, k)) {
            strcpy(out, g_store[i].v);
            return (int)strlen(out);
        }
    }
    out[0] = '\0';
    return 0;
}

const char *lookup_prop(const char *k) {
    for (int i = 0; i < g_count; ++i) {
        if (!strcmp(g_store[i].k, k)) return g_store[i].v;
    }
    return "";
}
'''

MAPS_FILTER_TEST_C = r'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

extern int sd_maybe_filter_proc_maps_openat(int dirfd, const char *path, int flags, int orig_fd);

int main(void) {
    int fd = (int)syscall(SYS_memfd_create, "fake_maps", 0);
    if (fd < 0) return 2;
    const char *sample =
        "7f1000-7f2000 r-xp 00000000 00:00 1 /opt/saildroid/releases/0.4.4/lib/libart.so\n"
        "7f3000-7f4000 r-xp 00000000 00:00 2 /fixture-gpu/lib/libgallium-26.1.0.so\n"
        "7f5000-7f6000 r-xp 00000000 00:00 3 /fixture-gpu/lib/libvulkan_freedreno.so\n"
        "7f7000-7f8000 rw-s 00000000 00:00 4 /home/defaultuser/.cache/mesa_shader_cache/index\n"
        "7f9000-7fa000 rw-s 00000000 00:00 5 /memfd:mesa-shared (deleted)\n"
        "7fa000-7fa100 rw-p 00000100 00:01 7 /home/art/apps/fixture/data/files/guest (deleted)\n"
        "7fa100-7fa200 r-xp 00000200 00:01 8 /opt/saildroid/releases/current/lib/libsdcompat.so\n"
        "7fa200-7fa300 rw-p 00000300 00:01 9 /vendor-ro/lib64/private.so\n"
        "7fb000-7fc000 r-xp 00000000 00:00 6 /home/art/apps/fixture/lib/libguest.so\n";
    if (write(fd, sample, strlen(sample)) != (ssize_t)strlen(sample)) return 3;
    lseek(fd, 0, SEEK_SET);

    int filtered = sd_maybe_filter_proc_maps_openat(AT_FDCWD, "/proc/self/maps", O_RDONLY, fd);
    if (filtered < 0 || filtered == fd) { fprintf(stderr, "FAIL maps not filtered\n"); return 4; }
    char buf[4096] = {0};
    ssize_t n = read(filtered, buf, sizeof(buf) - 1);
    close(filtered);
    if (n <= 0) return 5;
    if (!strstr(buf, "libart.so") || !strstr(buf, "libguest.so")) {
        fprintf(stderr, "FAIL android libs missing:\n%s\n", buf);
        return 6;
    }
    if (!strstr(buf, "00000000 00:00 1 /system/lib64/libart.so\n") ||
        !strstr(buf, "00000100 00:01 7 /data/user/0/fixture/files/guest (deleted)\n") ||
        !strstr(buf, "7fa100-7fa200 r-xp 00000200 00:01 8\n") ||
        strstr(buf, "7fa200-7fa300") || strstr(buf, "/opt/saildroid/")) return 8;
    if (strstr(buf, "fixture-gpu") || strstr(buf, "libgallium") ||
        strstr(buf, "freedreno") || strstr(buf, "mesa_shader_cache") ||
        strstr(buf, "mesa-shared")) {
        fprintf(stderr, "FAIL host mesa lines leaked:\n%s\n", buf);
        return 7;
    }
    printf("MESA_MAPS_FILTER=PASS\n");
    return 0;
}
'''


def test_mesa_gl_normalization(root: Path) -> None:
    lib_dir = root / 'gl_libs'
    lib_dir.mkdir()
    (lib_dir / 'mock_egl.c').write_text(MOCK_EGL_MESA_C, encoding='utf-8')
    (lib_dir / 'mock_gles.c').write_text(MOCK_GLES_MESA_C, encoding='utf-8')
    (lib_dir / 'harness.c').write_text(HARNESS_GL_C, encoding='utf-8')

    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-Wl,-soname,libEGL.so.1', str(lib_dir / 'mock_egl.c'),
                    '-o', str(lib_dir / 'libEGL.so.1')], check=True)
    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-Wl,-soname,libGLESv2.so.2', str(lib_dir / 'mock_gles.c'),
                    '-o', str(lib_dir / 'libGLESv2.so.2')], check=True)
    egl_host_so = lib_dir / 'egl_host_test.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(REPO / 'native/compat/runtime-egl-host.c'),
                    '-o', str(egl_host_so), '-ldl', '-pthread'], check=True)
    harness = lib_dir / 'harness'
    subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(lib_dir / 'harness.c'), '-o', str(harness), '-ldl'], check=True)

    env = dict(os.environ)
    env['LD_LIBRARY_PATH'] = f"{lib_dir}:{env.get('LD_LIBRARY_PATH', '')}"
    r = subprocess.run([str(harness), str(egl_host_so)], env=env, capture_output=True, text=True)
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
    assert 'MESA_GL_NORM=PASS' in r.stdout, r.stdout


def test_board_properties_sync(root: Path) -> None:
    bdir = root / 'board'
    bdir.mkdir()
    (bdir / 'priv.c').write_text(PRIVATE_PROPS_C, encoding='utf-8')
    priv_so = bdir / 'priv.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(bdir / 'priv.c'), '-o', str(priv_so)], check=True)

    soc_file = bdir / 'soc_machine'
    dt_file = bdir / 'dt_compatible'
    soc_file.write_text('SAMPLE\n', encoding='utf-8')
    dt_file.write_bytes(b'vendor,sample-mtp\x00vendor,sample\x00vendor,mtp\x00')

    hw_so = bdir / 'hw.so'
    subprocess.run([
        'gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
        f'-DSD_HOST_SOC_MACHINE_FILE="{soc_file}"',
        f'-DSD_HOST_DT_COMPATIBLE_FILE="{dt_file}"',
        str(REPO / 'native/compat/runtime-hardware-properties.c'),
        '-o', str(hw_so), '-ldl', '-pthread',
    ], check=True)

    priv = ctypes.CDLL(str(priv_so))
    priv.bionic___system_property_set.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
    priv.lookup_prop.argtypes = [ctypes.c_char_p]
    priv.lookup_prop.restype = ctypes.c_char_p

    hw = ctypes.CDLL(str(hw_so))
    hw.sd_import_host_board_properties.argtypes = [ctypes.c_void_p]
    hw.sd_import_host_board_properties.restype = ctypes.c_int

    def seed_fixture():
        priv.reset_props()
        for k, v in [
            ('ro.product.manufacturer', 'Vendor'),
            ('ro.product.brand', 'Vendor'),
            ('ro.product.model', 'Example Model'),
            ('ro.product.name', 'fixture'),
            ('ro.product.device', 'fixture'),
            ('ro.product.board', 'previous'),
            ('ro.board.platform', 'legacy'),
            ('ro.build.flavor', 'full_previous-user'),
            ('ro.build.version.release', '9'),
            ('ro.build.id', 'SAILDROID28'),
            ('ro.build.version.incremental', 'saidroid-api28-pr7'),
            ('ro.build.type', 'user'),
            ('ro.build.tags', 'dev-keys'),
            ('ro.build.fingerprint', 'generic/generic/generic:9/1/1:user/dev-keys'),
            ('ro.opengles.version', '196608'),
            ('ro.build.date.utc', '1450000000'),
        ]:
            priv.bionic___system_property_set(k.encode(), v.encode())

    # Case 1: /sys/devices/soc0/machine = SAMPLE -> sample
    seed_fixture()
    assert hw.sd_import_host_board_properties(priv._handle) == 1
    assert priv.lookup_prop(b'ro.product.board') == b'fixture'
    assert priv.lookup_prop(b'ro.build.product') == b'fixture'
    assert priv.lookup_prop(b'ro.board.platform') == b'sample'
    assert priv.lookup_prop(b'ro.boot.hardware') == b'sample'
    assert priv.lookup_prop(b'ro.build.flavor') == b'fixture-user'
    assert priv.lookup_prop(b'ro.product.vendor.manufacturer') == b'Vendor'
    assert priv.lookup_prop(b'ro.product.vendor.model') == b'Example Model'
    assert priv.lookup_prop(b'ro.product.vendor.device') == b'fixture'
    assert priv.lookup_prop(b'ro.build.characteristics') == b'default'
    assert priv.lookup_prop(b'ro.opengles.version') == b'196610'
    assert priv.lookup_prop(b'ro.build.date.utc') == b'1567641600'
    assert priv.lookup_prop(b'ro.adb.secure') == b'1'
    assert priv.lookup_prop(b'init.svc.adbd') == b'stopped'
    assert priv.lookup_prop(b'ro.build.tags') == b'release-keys'
    assert priv.lookup_prop(b'ro.boot.verifiedbootstate') == b'green'
    assert priv.lookup_prop(b'ro.build.fingerprint') == b'Vendor/fixture/fixture:9/SAILDROID28/saidroid-api28-pr7:user/release-keys'

    # Case 1b: multi-word soc0/machine description extracts trailing SoC identifier
    soc_file.write_text('Board based on Chipset Vendor, Inc SOC9000\n', encoding='utf-8')
    seed_fixture()
    assert hw.sd_import_host_board_properties(priv._handle) == 1
    assert priv.lookup_prop(b'ro.board.platform') == b'soc9000'
    assert priv.lookup_prop(b'ro.hardware') == b'soc9000'

    # Case 2: soc_machine missing -> fallback to device-tree compatible (vendor,sample)
    soc_file.unlink()
    seed_fixture()
    assert hw.sd_import_host_board_properties(priv._handle) == 1
    assert priv.lookup_prop(b'ro.board.platform') == b'sample'

    # Case 3: both missing -> fallback to device name
    dt_file.unlink()
    seed_fixture()
    assert hw.sd_import_host_board_properties(priv._handle) == 1
    assert priv.lookup_prop(b'ro.board.platform') == b'fixture'


def test_mesa_proc_maps_filter(root: Path) -> None:
    mdir = root / 'maps'
    mdir.mkdir()
    (mdir / 'test.c').write_text(MAPS_FILTER_TEST_C, encoding='utf-8')
    # Stub ashmem symbols required by runtime-sandbox-path.c when compiled standalone.
    (mdir / 'stubs.c').write_text(
        '#include <sys/stat.h>\n'
        'int sd_ashmem_open_fallback(int flags) { (void)flags; return -1; }\n'
        'void sd_ashmem_fixup_stat(int fd, struct stat *buf) { (void)fd; (void)buf; }\n',
        encoding='utf-8',
    )
    bin_path = mdir / 'test_maps'
    subprocess.run([
        'gcc', '-O2', '-Wall', '-Wextra', '-Werror',
        str(REPO / 'native/compat/runtime-sandbox-path.c'),
        str(mdir / 'stubs.c'),
        str(mdir / 'test.c'),
        '-o', str(bin_path), '-ldl', '-pthread',
    ], check=True)
    env = dict(os.environ, LIBGL_DRIVERS_PATH='/fixture-gpu/lib/dri', MESA_LOADER_DRIVER_OVERRIDE='zink')
    r = subprocess.run([str(bin_path)], env=env, capture_output=True, text=True)
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
    assert 'MESA_MAPS_FILTER=PASS' in r.stdout, r.stdout


ANDROID_PATHS_TEST_C = r'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern const char *sd_compat_remap_android_path(const char *path, char *buf, size_t buf_sz);
extern int sd_maybe_open_runtime_build_prop(const char *orig_path, int flags);

int bionic___system_property_get(const char *k, char *out) {
    if (!strcmp(k, "ro.product.model")) { return (int)strlen(strcpy(out, "Example Model")); }
    if (!strcmp(k, "ro.product.device")) { return (int)strlen(strcpy(out, "fixture")); }
    if (!strcmp(k, "ro.board.platform")) { return (int)strlen(strcpy(out, "sample")); }
    out[0] = '\0';
    return 0;
}

int main(void) {
    char buf[PATH_MAX];
    const char *p1 = sd_compat_remap_android_path("/system/etc/hosts", buf, sizeof(buf));
    if (!strstr(p1, "/system/etc/hosts") || strcmp(p1, "/system/etc/hosts") == 0) {
        fprintf(stderr, "FAIL etc remap=%s\n", p1);
        return 10;
    }
    const char *p2 = sd_compat_remap_android_path("/sdcard/DCIM", buf, sizeof(buf));
    if (!strstr(p2, "/DCIM") || strcmp(p2, "/sdcard/DCIM") == 0) {
        fprintf(stderr, "FAIL sdcard remap=%s\n", p2);
        return 11;
    }
    const char *p3 = sd_compat_remap_android_path("/storage/emulated/0/Download", buf, sizeof(buf));
    if (!strstr(p3, "/Download") || strcmp(p3, "/storage/emulated/0/Download") == 0) {
        fprintf(stderr, "FAIL emulated remap=%s\n", p3);
        return 12;
    }
    int fd = sd_maybe_open_runtime_build_prop("/system/build.prop", O_RDONLY | O_CLOEXEC);
    if (fd < 0) { fprintf(stderr, "FAIL build.prop memfd\n"); return 13; }
    char prop_txt[4096] = {0};
    ssize_t n = read(fd, prop_txt, sizeof(prop_txt) - 1);
    close(fd);
    if (n <= 0 || !strstr(prop_txt, "ro.product.model=Example Model") ||
        !strstr(prop_txt, "ro.product.device=fixture") ||
        !strstr(prop_txt, "ro.board.platform=sample") ||
        strstr(prop_txt, "Stale Model")) {
        fprintf(stderr, "FAIL live build.prop:\n%s\n", prop_txt);
        return 14;
    }
    printf("ANDROID_PATHS_REMAP=PASS\n");
    return 0;
}
'''


def test_android_virtual_paths(root: Path) -> None:
    adir = root / 'android_paths'
    aroot = adir / 'android_root'
    ext = adir / 'ext_storage'
    (aroot / 'system/etc').mkdir(parents=True)
    (aroot / 'bin').mkdir(parents=True)
    ext.mkdir(parents=True)
    (aroot / 'build.prop').write_text(
        'ro.product.model=Stale Model\n'
        'ro.product.device=previous\n'
        'ro.build.version.sdk=28\n',
        encoding='utf-8',
    )
    (adir / 'stubs.c').write_text(
        '#include <sys/stat.h>\n'
        'int sd_ashmem_open_fallback(int flags) { (void)flags; return -1; }\n'
        'void sd_ashmem_fixup_stat(int fd, struct stat *buf) { (void)fd; (void)buf; }\n',
        encoding='utf-8',
    )
    (adir / 'test.c').write_text(ANDROID_PATHS_TEST_C, encoding='utf-8')
    bin_path = adir / 'test_paths'
    subprocess.run([
        'gcc', '-O2', '-Wall', '-Wextra', '-Werror', '-rdynamic',
        f'-DSD_HOST_SYSTEM_DIR="{adir / "missing_system"}"',
        f'-DSD_HOST_SDCARD_DIR="{adir / "missing_sdcard"}"',
        f'-DSD_HOST_STORAGE_EMULATED_DIR="{adir / "missing_emulated"}"',
        str(REPO / 'native/compat/runtime-sandbox-path.c'),
        str(adir / 'stubs.c'),
        str(adir / 'test.c'),
        '-o', str(bin_path), '-ldl', '-pthread',
    ], check=True)
    env = dict(os.environ, ANDROID_ROOT=str(aroot), EXTERNAL_STORAGE=str(ext))
    r = subprocess.run([str(bin_path)], env=env, capture_output=True, text=True)
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
    assert 'ANDROID_PATHS_REMAP=PASS' in r.stdout, r.stdout


def main() -> None:
    with tempfile.TemporaryDirectory(prefix='sd-mesa-board-compat-') as tmp:
        root = Path(tmp)
        test_mesa_gl_normalization(root)
        test_board_properties_sync(root)
        test_mesa_proc_maps_filter(root)
        test_android_virtual_paths(root)
    print('MESA_BOARD_COMPAT=PASS|gl_norm=true|board_props=true|maps_filter=true|android_paths=true')


if __name__ == '__main__':
    main()
