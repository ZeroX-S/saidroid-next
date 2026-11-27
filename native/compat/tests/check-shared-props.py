#!/usr/bin/env python3
"""Verify read-only mmap host-props.bin snapshot import, seq-lock updates, security checks, and sd_apply_host_timezone_id."""
import ctypes
import mmap
import os
from pathlib import Path
import struct
import subprocess
import tempfile


PRIVATE = r'''
#include <stdlib.h>
#include <string.h>

static const char *kKeys[] = {
    "hwservicemanager.ready",
    "ro.product.manufacturer",
    "ro.product.brand",
    "ro.product.model",
    "ro.product.name",
    "ro.product.device",
    "persist.sys.timezone",
};
static char g_values[7][92];
static int g_writes;

void reset(void) {
    for (int i = 0; i < 7; ++i) strcpy(g_values[i], "baseline");
    strcpy(g_values[6], "UTC");
    g_writes = 0;
}

int bionic___system_property_get(const char *key, char *out) {
    for (int i = 0; i < 7; ++i) {
        if (!strcmp(key, kKeys[i])) {
            strcpy(out, g_values[i]);
            return (int)strlen(out);
        }
    }
    return 0;
}

int bionic___system_property_set(const char *key, const char *value) {
    ++g_writes;
    for (int i = 0; i < 7; ++i) {
        if (!strcmp(key, kKeys[i])) {
            strncpy(g_values[i], value, 91);
            g_values[i][91] = '\0';
            return 0;
        }
    }
    abort();
}

const char *get_value(int index) { return g_values[index]; }
const char *get_env_tz(void) { const char *v = getenv("TZ"); return v ? v : ""; }
int write_count(void) { return g_writes; }

#include <time.h>
double bench_import_us(int (*fn)(void *), void *handle, int iterations) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < iterations; ++i) {
        if (fn(handle) != 1) return -1.0;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ns = (double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec);
    return (ns / 1000.0) / (double)iterations;
}
'''


def pack_snapshot(
    *,
    magic=0x53445052,
    version=1,
    serial=2,
    flags=7,
    hw_ready='true',
    product_source='ro.product.vendor.',
    manufacturer='Acme',
    brand='acme',
    model='Model-X',
    name='acme_global',
    device='acmex',
    timezone='Asia/Shanghai',
):
    def fixed(text, size):
        raw = text.encode('utf-8')
        assert len(raw) < size
        return raw + b'\0' * (size - len(raw))

    blob = struct.pack('<IIII', magic, version, serial, flags)
    blob += fixed(hw_ready, 16)
    blob += fixed(product_source, 32)
    blob += fixed(manufacturer, 92)
    blob += fixed(brand, 92)
    blob += fixed(model, 92)
    blob += fixed(name, 92)
    blob += fixed(device, 92)
    blob += fixed(timezone, 92)
    assert len(blob) == 616
    return blob


def main():
    repo = Path(__file__).resolve().parents[3]
    source = repo / 'native/compat/runtime-hardware-properties.c'
    sd_tz_java = (repo / 'scripts/device/SdTimeZone.java').read_text(encoding='utf-8')
    assert 'Thread.sleep' not in sd_tz_java, 'SdTimeZone.java must not poll with Thread.sleep'

    with tempfile.TemporaryDirectory(prefix='sd-shared-props-') as tmp:
        root = Path(tmp)
        private_src = root / 'private.c'
        private_src.write_text(PRIVATE, encoding='utf-8', newline='\n')
        private_so = root / 'private.so'
        helper_so = root / 'helper.so'

        subprocess.run(
            ['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
             str(private_src), '-o', str(private_so)],
            check=True,
        )
        # Compile WITHOUT any -DSD_HOST_* overrides so SD_ALLOW_SHARED_PROPS_MMAP == 1.
        subprocess.run(
            ['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
             str(source), '-o', str(helper_so), '-ldl', '-pthread'],
            check=True,
        )

        state = ctypes.CDLL(str(private_so))
        state.get_value.argtypes = [ctypes.c_int]
        state.get_value.restype = ctypes.c_char_p
        state.get_env_tz.restype = ctypes.c_char_p
        state.write_count.restype = ctypes.c_int

        adapter = ctypes.CDLL(str(helper_so))
        import_hw = adapter.sd_import_host_hardware_properties
        import_hw.argtypes = [ctypes.c_void_p]
        import_hw.restype = ctypes.c_int

        import_prod = adapter.sd_import_host_product_properties
        import_prod.argtypes = [ctypes.c_void_p]
        import_prod.restype = ctypes.c_int

        import_tz = adapter.sd_import_host_timezone_properties
        import_tz.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        import_tz.restype = ctypes.c_int

        apply_tz = adapter.sd_apply_host_timezone_id
        apply_tz.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
        apply_tz.restype = ctypes.c_int

        xdg = root / 'xdg'
        sd_dir = xdg / 'saildroid'
        sd_dir.mkdir(parents=True)
        xdg.chmod(0o700)
        sd_dir.chmod(0o700)
        os.environ['XDG_RUNTIME_DIR'] = str(xdg)

        props_file = sd_dir / 'host-props.bin'

        def write_props(blob, mode=0o600):
            tmp_file = sd_dir / 'host-props.bin.tmp'
            tmp_file.write_bytes(blob)
            tmp_file.chmod(mode)
            os.replace(tmp_file, props_file)

        # 1. Valid mmap snapshot imports hw, product, and timezone with zero dlopen.
        write_props(pack_snapshot())
        state.reset()
        tz_buf = ctypes.create_string_buffer(92)
        assert import_hw(state._handle) == 1
        assert import_prod(state._handle) == 1
        assert import_tz(state._handle, tz_buf) == 1
        vals = [state.get_value(i).decode() for i in range(7)]
        assert vals == ['true', 'Acme', 'acme', 'Model-X', 'acme_global', 'acmex', 'Asia/Shanghai'], vals
        assert tz_buf.value.decode() == 'Asia/Shanghai'
        assert state.get_env_tz().decode() == 'Asia/Shanghai'

        # 2. Measure warm mmap latency (< 10 us average over 1000 native calls).
        bench_fn = state.bench_import_us
        bench_fn.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
        bench_fn.restype = ctypes.c_double
        saved_stderr = os.dup(2)
        devnull = os.open(os.devnull, os.O_WRONLY)
        try:
            os.dup2(devnull, 2)
            fn_ptr = ctypes.cast(import_hw, ctypes.c_void_p)
            avg_us = bench_fn(fn_ptr, state._handle, 1000)
        finally:
            os.dup2(saved_stderr, 2)
            os.close(saved_stderr)
            os.close(devnull)
        assert 0.0 < avg_us < 10.0, f'mmap import too slow: {avg_us:.2f} us'

        # 3. In-place seq-lock update on the same inode is observed immediately.
        with props_file.open('r+b') as fh:
            mm = mmap.mmap(fh.fileno(), 616)
            mm[8:12] = struct.pack('<I', 3)  # odd = writing
            new_tz = b'Europe/Berlin' + b'\0' * (92 - len('Europe/Berlin'))
            mm[616 - 92:616] = new_tz
            mm[8:12] = struct.pack('<I', 4)  # even = committed
            mm.close()
        assert import_tz(state._handle, tz_buf) == 1
        assert tz_buf.value.decode() == 'Europe/Berlin'
        assert state.get_value(6).decode() == 'Europe/Berlin'
        assert state.get_env_tz().decode() == 'Europe/Berlin'

        # 4. Security & integrity rejections: bad mode, symlink, size, magic, version, odd serial.
        #    When host-props.bin is rejected on non-hybris Linux, hw/product imports return 0
        #    and do NOT write the bogus snapshot values.
        bad_cases = [
            ('bad-mode-0644', pack_snapshot(model='ShouldNotLoad'), 0o644),
            ('bad-magic', pack_snapshot(magic=0xDEADBEEF, model='ShouldNotLoad'), 0o600),
            ('bad-version', pack_snapshot(version=2, model='ShouldNotLoad'), 0o600),
            ('odd-serial', pack_snapshot(serial=3, model='ShouldNotLoad'), 0o600),
            ('truncated-size', pack_snapshot(model='ShouldNotLoad')[:128], 0o600),
        ]
        for label, blob, mode in bad_cases:
            write_props(blob, mode=mode)
            state.reset()
            assert import_hw(state._handle) == 0, label
            assert import_prod(state._handle) == 0, label
            assert state.get_value(3).decode() == 'baseline', label

        # Symlink rejection
        target_real = sd_dir / 'real-props.bin'
        target_real.write_bytes(pack_snapshot(model='SymlinkTarget'))
        target_real.chmod(0o600)
        props_file.unlink()
        props_file.symlink_to(target_real)
        state.reset()
        assert import_hw(state._handle) == 0
        assert import_prod(state._handle) == 0
        assert state.get_value(3).decode() == 'baseline'
        props_file.unlink()
        target_real.unlink()

        # 5. Absent host-props.bin falls back cleanly without crashing.
        state.reset()
        assert import_hw(state._handle) == 0
        assert import_prod(state._handle) == 0

        # 6. sd_apply_host_timezone_id validation and application.
        state.reset()
        assert apply_tz(state._handle, b'Asia/Tokyo', tz_buf) == 1
        assert tz_buf.value.decode() == 'Asia/Tokyo'
        assert state.get_value(6).decode() == 'Asia/Tokyo'
        assert state.get_env_tz().decode() == 'Asia/Tokyo'
        for bad_id in (b'', b'../etc/passwd', b'Bad Zone', b'/Asia/Tokyo', b'A' * 92):
            assert apply_tz(state._handle, bad_id, tz_buf) == 0, bad_id
        assert state.get_value(6).decode() == 'Asia/Tokyo'

        print(
            f'SHARED_PROPS=PASS|mmap_avg_us={avg_us:.2f}|cases=mmap-import,seqlock-update,'
            'bad-mode,bad-magic,bad-version,odd-serial,truncated,symlink,absent-fallback,apply-tz-id'
        )


if __name__ == '__main__':
    main()
