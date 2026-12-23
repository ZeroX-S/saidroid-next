"""Check build inputs and the corresponding bytes before sealing a component."""
from pathlib import Path
import hashlib
import json
import shutil

REPO = Path(__file__).resolve().parents[2]
OUTPUTS = {
    'saildroid-host': 'libexec/saildroid-host',
    'saildroid-app': 'libexec/saildroid-app',
    'saildroid-launch': 'libexec/saildroid-launch',
    'libsdbridge.so': 'lib/libsdbridge.so',
    'libsdcompat.so': 'lib/libsdcompat.so',
    'runtime.jar': 'lib/runtime.jar',
    'webview-host/sdwebviewd': 'libexec/sdwebviewd',
}
INPUTS = {
    'native/host/host-entry.cpp', 'native/host/app-filesystem-policy.hpp',
    'native/host/host-bootstrap.c', 'native/compat/runtime-gles-guard.inc',
    'native/launcher/saildroid-launch.c', 'native/host/host-props.hpp',
    'native/compat/runtime-hardware-properties.c', 'native/compat/sd-host-probe.h',
    'native/compat/sd-shared-props.h',
    'native/compat/runtime-egl-host.c', 'scripts/device/sdbridge.c',
    'scripts/device/SdStorageManager.java', 'scripts/device/SdTelephonyService.java',
}


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def check(path, expected):
    if not path.is_file() or path.is_symlink() or digest(path) != expected:
        raise ValueError(f'Missing or stale build input/output: {path}')


def check_product(product, linker, getprop=None):
    manifest = json.loads((product / 'manifest.json').read_text())
    sources = {**manifest['native_sources'], **manifest['sources']}
    if INPUTS - sources.keys():
        raise ValueError(f'Incomplete product inputs: {sorted(INPUTS - sources.keys())}')
    for relative, expected in sources.items():
        check(REPO / relative, expected)
    files = dict(manifest['files'])
    files.update({'webview-host/' + name: value for name, value in manifest['webview_host']['files'].items()})
    for relative, expected in files.items():
        check(product / relative, expected)
    targets = {target: files[name] for name, target in OUTPUTS.items()}
    bionic = json.loads((linker / 'manifest.json').read_text())
    for name in ('libc/props.c', 'libc/libc.c', 'linker/linker.c', 'linker/dlfcn.c', 'meson.build'):
        path = 'third_party/bionic_translation/' + name
        sources[path] = bionic['sources'][name]
        check(REPO / path, sources[path])
    for name in ('libdl_bio.so.0', 'libc_bio.so.0'):
        expected = bionic['files'][name]['sha256']
        check(linker / name, expected)
        targets['lib/' + name] = expected
    targets['lib/linker/libdl_bio.so.0'] = targets['lib/libdl_bio.so.0']
    if getprop:
        from private_getprop_runtime import validate_getprop
        command = validate_getprop(getprop, REPO)
        check(getprop / 'libc_bio.so.0', targets['lib/libc_bio.so.0'])
        sources['native/commands/private-getprop.cpp'] = command['source_sha256']
        targets['bin/getprop'] = command['binary_sha256']
        targets['lib/private-getprop/libc_bio.so.0'] = targets['lib/libc_bio.so.0']
    sources['scripts/runtime/package-component.py'] = digest(REPO / 'scripts/runtime/package-component.py')
    return {'sources': sources, 'files': targets}


def write_receipt(root, record):
    record['files']['build.prop'] = digest(root / 'build.prop')
    for name, expected in record['files'].items():
        check(root / name, expected)
    receipt = root / 'share/build/product-inputs.json'
    receipt.parent.mkdir(parents=True, exist_ok=True)
    receipt.write_text(json.dumps(record, sort_keys=True, indent=2) + '\n')


def refresh_component(base, output, product, linker, getprop, properties):
    """Refresh a verified, extracted release. Always stage in a new directory."""
    base = base.resolve()
    seal = Path('share/packaging/activation-manifest.json')
    manifest = json.loads((base / seal).read_text())
    if manifest['api'] != 28 or output.exists() or output.resolve().is_relative_to(base):
        raise ValueError('Expected a new staging directory outside the API 28 input')
    record = check_product(product, linker, getprop)
    for name, info in manifest['files'].items():
        check(base / name, info['sha256'])
    check(base / 'libexec/sdwebviewd', record['files']['libexec/sdwebviewd'])
    shutil.copytree(base, output, symlinks=True)
    (output / seal).unlink()

    def install(src, name):
        dest = output / name
        if name not in manifest['files'] or not dest.resolve().is_relative_to(output.resolve()):
            raise ValueError(f'Unexpected destination: {name}')
        shutil.copyfile(src, dest)

    for name, target in OUTPUTS.items():
        if target != 'libexec/sdwebviewd':
            install(product / name, target)
    for name in manifest['files']:
        if Path(name).name in ('libc_bio.so.0', 'libdl_bio.so.0'):
            install(linker / Path(name).name, name)
            record['files'][name] = record['files']['lib/' + Path(name).name]
    install(getprop / 'getprop', 'bin/getprop')
    install(getprop / 'NOTICE', 'share/licenses/private-getprop-NOTICE')
    setup = 'scripts/packaging/saildroid-setup.py'
    install(REPO / setup, 'bin/saildroid-setup')
    record['files']['bin/saildroid-setup'] = record['sources'][setup] = digest(REPO / setup)
    # Retain extra renderer settings from the input component, never old identity values.
    extra = {k: v for k, v in (line.split('=', 1) for line in (base / 'build.prop').read_text().splitlines()
                               if line.startswith('debug.'))}
    if (base / 'android-libs/libsdhwui-native.so').is_file():
        properties = properties.replace('ro.opengles.version=0', 'ro.opengles.version=196608')
        extra['debug.hwui.renderer'] = 'skiagl'
    (output / 'build.prop').write_text(properties + ''.join(f'{k}={v}\n' for k, v in extra.items()))
    write_receipt(output, record)
    print(f'PRODUCT_REFRESH=PASS|files={len(record["files"])}|sources={len(record["sources"])}')
