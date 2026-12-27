"""Check live public device imports using the actual native adapter."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import subprocess
import tempfile


HOST = r'''
#include <stdlib.h>
#include <string.h>
int my_property_get(const char *key, char *out, const char *fallback) {
    const char *value = getenv(key);
    if (!value) value = fallback;
    size_t length = strlen(value);
    size_t copied = length < 92 ? length : 91;
    memcpy(out, value, copied);
    out[copied] = '\0';
    return length;
}
int my_property_set(const char *key, const char *value) {
    (void)key; (void)value;
    abort();
}
'''

PRIVATE = r'''
#include <stdlib.h>
#include <string.h>
static const char *keys[] = {"ro.product.manufacturer", "ro.product.brand", "ro.product.model",
                            "ro.product.name", "ro.product.device", "ro.build.version.sdk",
                            "ro.build.version.release", "ro.build.tags",
                            "dalvik.vm.heapsize", "dalvik.vm.heapgrowthlimit",
                            "dalvik.vm.heapstartsize", "ro.config.low_ram"};
static char values[12][92];
static int calls;
void reset(void) {
    for (int index = 0; index < 8; ++index) strcpy(values[index], "baseline");
    strcpy(values[5], "28"); strcpy(values[6], "9"); strcpy(values[7], "test-keys");
    calls = 0;
}
int bionic___system_property_set(const char *key, const char *value) {
    ++calls;
    const char *fail = getenv("SD_PRODUCT_FAIL_AT");
    if (fail && calls == atoi(fail)) return -1;
    for (int index = 0; index < 12; ++index) {
        if (!strcmp(key, keys[index])) {
            strcpy(values[index], value);
            return 0;
        }
    }
    abort();
}
const char *get(int index) { return values[index]; }
int writes(void) { return calls; }
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path)
    arguments = parser.parse_args()
    repository = Path(__file__).resolve().parents[3]
    source = arguments.source or repository / 'native/compat/runtime-hardware-properties.c'
    fields = ('manufacturer', 'brand', 'model', 'name', 'device')
    vendor = dict(zip(('ro.product.vendor.' + name for name in fields),
                      ('Vendor', 'Vendor', 'Example Model', 'fixture_global', 'fixture')))
    system = dict(zip(('ro.product.' + name for name in fields),
                      ('Other', 'other', 'Other Model', 'sibling', 'sibling')))
    with tempfile.TemporaryDirectory(prefix='sd-product-properties-') as temporary:
        root = Path(temporary)
        host_source = root / 'host.c'
        host_source.write_text(HOST, encoding='utf-8', newline='\n')
        private_source = root / 'private.c'
        private_source.write_text(PRIVATE, encoding='utf-8', newline='\n')
        host, private, helper = (root / name for name in ('host.so', 'private.so', 'helper.so'))
        hardware = root / 'hw-release'
        hardware.write_text('ID=fixture\nMER_HA_DEVICE=fixture\nNAME="Vendor Vendor Tablet"\n')
        subprocess.run(['gcc', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror',
                        str(host_source), '-o', str(host)], check=True)
        subprocess.run(['gcc', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror',
                        str(private_source), '-o', str(private)], check=True)
        subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-DSD_HOST_PROPERTY_LIBRARY="' + str(host) + '"',
                        '-DSD_HOST_HARDWARE_FILE="' + str(hardware) + '"',
                        str(source), '-o', str(helper), '-ldl'], check=True)
        state = ctypes.CDLL(str(private))
        state.get.argtypes = [ctypes.c_int]
        state.get.restype = ctypes.c_char_p
        adapter = ctypes.CDLL(str(helper))
        try:
            read = adapter.sd_import_host_product_properties
        except AttributeError:
            raise SystemExit('DEVICE_PRODUCT_REGRESSION=FAIL|live product import absent')
        read.argtypes = [ctypes.c_void_p]
        read.restype = ctypes.c_int
        completed = []

        def exercise(label, properties, expected=None, contents='ID=fixture\nMER_HA_DEVICE=fixture\n'):
            for name in list(os.environ):
                if (name.startswith(('ro.product.', 'ro.board.', 'ro.vendor.build.'))
                        or name == 'SD_PRODUCT_FAIL_AT'):
                    del os.environ[name]
            os.environ.update(properties)
            hardware.write_text(contents)
            hardware.chmod(0o644)
            host.chmod(0o755)
            state.reset()
            result = read(state._handle)
            actual = [state.get(index).decode() for index in range(8)]
            assert actual[5:] == ['28', '9', 'test-keys'], (label, actual)
            if expected is None:
                assert result == 0 and state.writes() == 0 and actual[:5] == ['baseline'] * 5, (label, result, actual)
            else:
                assert result == 1 and state.writes() == 5 and actual[:5] == expected, (label, result, actual)
            completed.append(label)

        values = list(vendor.values())
        exercise('vendor-group-over-sibling-system', {**system, **vendor}, values)
        current_system = {'ro.product.' + field: value for field, value in zip(fields, values)}
        exercise('complete-system-fallback', current_system, values)
        sibling_vendor = {key.replace('ro.product.', 'ro.product.vendor.'): value for key, value in system.items()}
        exercise('mismatched-vendor-system-fallback', {**sibling_vendor, **current_system}, values)
        odm = {key.replace('.vendor.', '.odm.'): value for key, value in vendor.items()}
        odm['ro.product.odm.model'] = os.urandom(6).hex()
        exercise('odm-before-system', {**sibling_vendor, **odm, **current_system}, list(odm.values()))
        exercise('vendor-before-odm', {**vendor, **odm, **current_system}, values)
        exercise('api28-first-api-level-preserved',
                 {**vendor, 'ro.product.first_api_level': '28', 'ro.vendor.build.version.sdk': '28'},
                 values)
        api28_guest = ['Google', 'google', 'Fixture', 'fixture', 'fixture']
        exercise('post-api28-product-first-api-level',
                 {**vendor, 'ro.product.first_api_level': '33'}, api28_guest)
        exercise('post-api28-board-first-api-level',
                 {**vendor, 'ro.board.first_api_level': '31'}, api28_guest)
        exercise('post-api28-vendor-sdk',
                 {**vendor, 'ro.vendor.build.version.sdk': '32'}, api28_guest)
        exercise('id-anchor-fallback', vendor, values, 'ID=fixture\n')
        exercise('quoted-hardware-device', vendor, values, 'ID="fixture"\nMER_HA_DEVICE=\'fixture\'\n')
        exercise('missing-all-product-fields', {})
        exercise('unconfirmed-sibling-group', system)
        for field in fields:
            missing = dict(vendor)
            del missing['ro.product.vendor.' + field]
            exercise('missing-' + field, missing)
        exercise('maximum-model-length', {**vendor, 'ro.product.vendor.model': 'x' * 91},
                 [values[0], values[1], 'x' * 91, values[3], values[4]])
        for label, field, value in (('padded-model', 'model', ' invalid'),
                                    ('control-model', 'model', 'invalid\nname'),
                                    ('non-ascii-model', 'model', '\u00e9'),
                                    ('invalid-comma-token', 'name', 'a,b'),
                                    ('oversize-model', 'model', 'x' * 91 + 'y'),
                                    ('invalid-device-token', 'device', '../fixture'),
                                    ('invalid-product-token', 'name', 'fixture global')):
            properties = dict(vendor)
            properties['ro.product.vendor.' + field] = value
            exercise(label, properties)
        exercise('invalid-adaptation-anchor', vendor, contents='MER_HA_DEVICE=../fixture\n')
        exercise('missing-adaptation-anchor', vendor, contents='NAME="Vendor Tablet"\n')
        exercise('unavailable-reader-setup', {})
        os.environ.update(vendor)
        host.chmod(0o666)
        state.reset()
        assert read(state._handle) == 0 and state.writes() == 0
        completed.append('untrusted-reader')
        host.chmod(0o755)
        hardware.write_text('ID=fixture\n')
        hardware.chmod(0o666)
        state.reset()
        assert read(state._handle) == 0 and state.writes() == 0
        completed.append('untrusted-adaptation')
        hardware.chmod(0o644)
        state.reset()
        os.environ['SD_PRODUCT_FAIL_AT'] = '3'
        assert read(state._handle) == -1 and state.writes() == 3
        del os.environ['SD_PRODUCT_FAIL_AT']
        os.environ.update(SAILDROID_EFFECTIVE_HEAP_MAX_MB='640',
                          SAILDROID_EFFECTIVE_HEAP_GROWTH_MB='448',
                          SAILDROID_EFFECTIVE_HEAP_START_MB='48', SAILDROID_EFFECTIVE_LOW_RAM='true')
        memory = adapter.sd_import_host_memory_properties
        memory.argtypes = [ctypes.c_void_p]
        assert memory(state._handle) == 1
        assert [state.get(i) for i in range(8, 12)] == [b'640m', b'448m', b'48m', b'true']
        completed.append('host-effective-heap-overrides')
        bridge = (repository / 'scripts/device/sdbridge.c').read_text(encoding='utf-8')
        command = (repository / 'native/commands/private-getprop.cpp').read_text(encoding='utf-8')
        assert 'if (sd_import_host_product_properties(gh) < 0)' in bridge
        assert 'sd_import_host_product_properties(handle)>=0' in command
        completed.append('failed-import-stops-bootstrap')
        print('DEVICE_PRODUCT_REGRESSION=PASS|cases=' + str(len(completed)) + '|private_table_only=true')
        print(json.dumps(completed))


if __name__ == '__main__':
    main()
