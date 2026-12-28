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
    'saildroid-binder-broker': 'libexec/saildroid-binder-broker',
    'saildroid-binder-setup': 'libexec/saildroid-binder-setup',
    'saildroid-containerd': 'libexec/saildroid-containerd',
    'saildroid-guestd': 'libexec/saildroid-guestd',
    'saildroid-sensors-hal': 'libexec/saildroid-sensors-hal',
    'saildroid-gnss-hal': 'libexec/saildroid-gnss-hal',
    'saildroid-vibrator-hal': 'libexec/saildroid-vibrator-hal',
    'saildroid-permission-broker': 'libexec/saildroid-permission-broker',
    'private-pm/pm': 'bin/pm',
    'saildroid-setup': 'bin/saildroid-setup',
    'saildroidctl': 'bin/saildroidctl',
    'saildroid-permissions': 'bin/saildroid-permissions',
    'dex2oat-wrapper': 'compiler/bin/dex2oat',
    'libsdbridge.so': 'lib/libsdbridge.so',
    'libsdcompat.so': 'lib/libsdcompat.so',
    'libsdkeystore.so': 'lib/libsdkeystore.so',
    'runtime.jar': 'lib/runtime.jar',
    'webview-host/sdwebviewd': 'libexec/sdwebviewd',
    'webview-host/sdwebview-host': 'libexec/sdwebview-host',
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
    targets = {target: files[name] for name, target in OUTPUTS.items() if name in files}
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
    shutil.copytree(base, output, symlinks=True)
    (output / seal).unlink()

    def install(src, name, mode=None):
        dest = output / name
        if not dest.resolve().is_relative_to(output.resolve()):
            raise ValueError(f'Unexpected destination: {name}')
        dest.parent.mkdir(parents=True, exist_ok=True)
        if dest.is_symlink():
            dest.unlink()
        shutil.copyfile(src, dest)
        if mode is not None:
            dest.chmod(mode)

    # Remove legacy runtime scripts and loose QML files replaced by native ELFs.
    for obsolete in (
        'bin/saildroid-binder-setup.py',
        'bin/saildroid-permission-service',
        'libexec/webview-engine.qml',
        'share/permissions/PermissionPrompt.qml',
    ):
        ob_path = output / obsolete
        if ob_path.exists() or ob_path.is_symlink():
            ob_path.unlink()

    for name, target in OUTPUTS.items():
        if target not in record['files']:
            continue
        mode = 0o755 if target.startswith(('bin/', 'libexec/', 'compiler/bin/')) else 0o644
        install(product / name, target, mode=mode)
    # Create native ELF symlinks for RPM %preun -p and permission service CLI.
    for link_rel, link_target in (
        ('bin/saildroid-rpm-preun', 'saildroid-setup'),
        ('bin/saildroid-permission-service', 'saildroid-permissions'),
    ):
        lp = output / link_rel
        if lp.exists() or lp.is_symlink():
            lp.unlink()
        lp.symlink_to(link_target)
    pm_manifest = 'share/build/private-pm/manifest.json'
    if (product / 'private-pm/manifest.json').is_file() and pm_manifest in manifest['files']:
        install(product / 'private-pm/manifest.json', pm_manifest)
    rt_json = output / 'runtime.json'
    if rt_json.is_file() and 'bin/pm' in record['files']:
        rt_meta = json.loads(rt_json.read_text())
        if isinstance(rt_meta.get('private_commands'), dict) and 'pm_sha256' in rt_meta['private_commands']:
            rt_meta['private_commands']['pm_sha256'] = record['files']['bin/pm']
            rt_json.write_text(json.dumps(rt_meta, indent=2) + '\n')
    for name in manifest['files']:
        if Path(name).name in ('libc_bio.so.0', 'libdl_bio.so.0'):
            install(linker / Path(name).name, name)
            record['files'][name] = record['files']['lib/' + Path(name).name]
    install(getprop / 'getprop', 'bin/getprop', mode=0o755)
    install(getprop / 'NOTICE', 'share/licenses/private-getprop-NOTICE', mode=0o644)
    # Retain extra renderer settings from the input component, never old identity values.
    extra = {k: v for k, v in (line.split('=', 1) for line in (base / 'build.prop').read_text().splitlines()
                               if line.startswith('debug.'))}
    if (base / 'android-libs/libsdhwui-native.so').is_file():
        properties = properties.replace('ro.opengles.version=0', 'ro.opengles.version=196608')
        extra['debug.hwui.renderer'] = 'skiagl'
    (output / 'build.prop').write_text(properties + ''.join(f'{k}={v}\n' for k, v in extra.items()))
    write_receipt(output, record)
    print(f'PRODUCT_REFRESH=PASS|files={len(record["files"])}|sources={len(record["sources"])}')
