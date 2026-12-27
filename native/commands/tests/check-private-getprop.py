#!/usr/bin/env python3
"""Run the packaged command and Bionic libraries in an isolated host tree."""
import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile


READER = r'''
#define _GNU_SOURCE
#include <link.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int check(struct dl_phdr_info *obj, size_t size, void *ctx) {
    (void)size;
    (void)ctx;
    if (strstr(obj->dlpi_name, "libpthread_bio.so") || strstr(obj->dlpi_name, "libc_bio.so")) {
        fprintf(stderr, "late host probe: %s\n", obj->dlpi_name);
        _exit(80);
    }
    return 0;
}
__attribute__((destructor)) static void closed(void) {
    dl_iterate_phdr(check, NULL);
    fputs("reader closed\n", stderr);
}
static int lookup(const char *key, char *value, const char *fallback) {
    dl_iterate_phdr(check, NULL);
    static const char *const props[][2] = { PROPERTIES };
    for (size_t i = 0; i < sizeof(props) / sizeof(*props); ++i)
        if (!strcmp(key, props[i][0])) return strlen(strcpy(value, props[i][1]));
    return strlen(strcpy(value, fallback));
}
#ifdef PRIMARY
int property_get(const char *k, char *v, const char *f) { return lookup(k, v, f); }
#endif
int my_property_get(const char *k, char *v, const char *f) {
#ifdef PRIMARY
    _exit(81);  /* When both exist, use the same primary symbol as the session. */
#endif
    return lookup(k, v, f);
}
'''


def check(root):
    pack = runpy.run_path(str(Path(__file__).resolve().parents[2] /
                             'compat/tests/check-shared-props.py'))['pack_snapshot']
    fields = ('manufacturer', 'brand', 'model', 'name', 'device')
    identity = {field: os.urandom(4).hex() for field in fields}
    props = {'ro.product.vendor.' + key: value for key, value in identity.items()}
    props['hwservicemanager.ready'] = 'true'
    rows = ','.join('{' + json.dumps(key) + ',' + json.dumps(value) + '}' for key, value in props.items())
    with tempfile.TemporaryDirectory(prefix='sd-getprop-') as tmp:
        tree = Path(tmp)
        for directory in ('lib', 'proc', 'usr/lib64', 'component', 'etc', 'run/user/0/saildroid'):
            (tree / directory).mkdir(parents=True)
        hw = tree / 'etc/hw-release'
        hw.write_text(f'ID={os.urandom(4).hex()}\nMER_HA_DEVICE={identity["device"]}\n'
                      'NAME="Example Fixture"\nPRETTY_NAME="Fixture (port)"\n')
        library = tree / 'usr/lib64/libandroid-properties.so.1'
        snapshot = tree / 'run/user/0/saildroid/host-props.bin'
        cli = tree / 'usr/bin/getprop'
        cli.parent.mkdir()
        cli.write_text('#!/usr/bin/python3\nimport sys\nprint(' + repr(props) + '.get(sys.argv[1], ""))\n')
        cli.chmod(0o755)
        shutil.copyfile(root / 'build.prop', tree / 'component/build.prop')
        setup_bin = root / 'bin/saildroid-setup'
        assert setup_bin.is_file() and setup_bin.open('rb').read(4) == b'\x7fELF', 'bin/saildroid-setup must be a native ELF'
        host = runpy.run_path(str(Path(__file__).resolve().parents[3] / 'scripts/packaging/saildroid-setup.py'))['Platform']()
        host.prefix = tree

        def compare_overlays(values):
            assert host.prepare_device_props(tree / 'component')
            for partition, group, build in [('system', 'ro.product.', 'ro.build.'),
                                            ('vendor', 'ro.product.vendor.', 'ro.vendor.build.')]:
                data = (tree / 'opt/saildroid/device-props' / (partition + '-build.prop')).read_text()
                assert '(port)' not in data
                overlay = dict(line.split('=', 1) for line in data.splitlines() if '=' in line)
                for key in [*(group + field for field in fields), build + 'fingerprint']:
                    assert overlay[key] == values[key], (key, overlay[key], values[key])

        def invoke(probes):
            result = subprocess.run([
                'unshare', '--user', '--map-root-user', '--mount', '--propagation', 'private',
                'sh', '-ec', '''
                    mount --rbind /proc "$1/proc"
                    mount --bind /lib "$1/lib"
                    mount --bind "$2" "$1/component"
                    exec env -i "$3" "$1" /component/bin/getprop
                ''', 'getprop-test', tree, root, shutil.which('chroot')],
                capture_output=True, text=True, timeout=10)
            assert result.returncode == 0, (result.returncode, result.stderr)
            assert result.stderr.count('reader closed') == probes, result.stderr
            return dict(line[1:-1].split(']: [', 1) for line in result.stdout.splitlines())

        for primary in (True, False):
            subprocess.run(['gcc', '-shared', '-O2', '-fPIC', '-Wall', '-Wextra', '-Werror',
                            *(['-DPRIMARY'] if primary else []), '-x', 'c', '-', '-o', library],
                           input=READER.replace('PROPERTIES', rows), text=True, check=True)
            values = invoke(1)
            assert values['hwservicemanager.ready'] == 'true'
            for field, expected in identity.items():
                assert values['ro.product.' + field] == values['ro.product.vendor.' + field] == expected
            fingerprint = '{brand}/{name}/{device}:'.format(**identity)
            assert values['ro.build.fingerprint'].startswith(fingerprint)
            assert values['ro.vendor.build.fingerprint'] == values['ro.build.fingerprint']
            compare_overlays(values)

        # Root-owned identity.prop overrides post-API-28 host properties identically in C and setup.
        override_id = {field: 'ov_' + os.urandom(3).hex() for field in fields}
        override_file = tree / 'opt/saildroid/device-props/identity.prop'
        override_file.parent.mkdir(parents=True, exist_ok=True)
        override_file.write_text(
            ''.join(f'ro.product.{k}={v}\n' for k, v in override_id.items()),
            encoding='utf-8',
        )
        override_file.chmod(0o644)
        ov_values = invoke(1)
        for field, expected in override_id.items():
            assert ov_values['ro.product.' + field] == ov_values['ro.product.vendor.' + field] == expected
        compare_overlays(ov_values)
        override_file.unlink()

        # A valid snapshot must prevent even the initial host-library load.
        snapshot.write_bytes(pack(**identity, hw_ready='false'))
        snapshot.chmod(0o600)
        assert invoke(0)['hwservicemanager.ready'] == 'false'
        snapshot.unlink()
        # Unconfirmed and unavailable readers both use the clean display name.
        fallback = os.urandom(4).hex()
        hw.write_text(f'ID={fallback}\nNAME="Example {fallback}"\nPRETTY_NAME="{fallback} (port)"\n')
        values = invoke(1)
        assert values['ro.product.model'] == fallback
        compare_overlays(values)
        library.unlink()
        assert invoke(0)['ro.product.model'] == fallback
        hw.unlink()
        assert invoke(0)['ro.build.version.sdk'] == '28'
    print('PRIVATE_GETPROP=PASS|env=empty|cold=both-symbols,alternate|warm=no-dlopen|fallback=verified|overlays=matched')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime-root', type=Path, required=True)
    check(parser.parse_args().runtime_root.resolve())
