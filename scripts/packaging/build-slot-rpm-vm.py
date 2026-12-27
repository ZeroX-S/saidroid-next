#!/usr/bin/env python3
"""Build a version-isolated add-on RPM for a high-API container slot (api33 / api35).

Enforces the exact same zero-runtime-script gate as build-runtime-rpm-vm.py:
zero .py/.sh/.qml files in the packaged slot and native RPM `-p` ELF activation.
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import stat
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rpm_policy


def digest(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def inventory(root: Path) -> dict:
    result = {'files': {}, 'symlinks': {}, 'directories': []}
    for path in sorted(root.rglob('*')):
        rel = path.relative_to(root).as_posix()
        if not re.fullmatch(r'[A-Za-z0-9_./+@=-]+', rel):
            raise ValueError('Unsafe slot RPM pathname: ' + rel)
        if path.is_symlink():
            target = os.readlink(path)
            if Path(target).is_absolute() or not path.resolve().is_relative_to(root.resolve()):
                raise ValueError('Symlink escapes slot root: ' + rel)
            result['symlinks'][rel] = target
        elif path.is_file():
            mode = stat.S_IMODE(path.stat().st_mode)
            if mode & 0o7022:
                raise ValueError('Writable or privileged slot file: ' + rel)
            result['files'][rel] = dict(sha256=digest(path), size=path.stat().st_size, mode=mode)
        elif path.is_dir():
            result['directories'].append(rel)
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--root', type=Path, required=True, help='Staged slot directory containing slot.json & system.img/rootfs')
    p.add_argument('--slot-id', choices=('api33', 'api35'), required=True)
    p.add_argument('--version', required=True)
    p.add_argument('--rpm-release', default='1')
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()

    if a.output.exists():
        raise ValueError('Output already exists')
    root = a.root.resolve()
    slot_meta = json.loads((root / 'slot.json').read_text(encoding='utf-8'))
    expected_api = 33 if a.slot_id == 'api33' else 35
    assert slot_meta.get('schema') == 'saildroid-runtime-slot-v1'
    assert slot_meta.get('slot_id') == a.slot_id and slot_meta.get('api') == expected_api
    assert (root / 'system.img').is_file() or (root / 'rootfs').is_dir(), 'Slot missing system.img or rootfs'

    inv = inventory(root)
    rpm_policy.audit_zero_scripts(root, inv['files'])

    a.output.mkdir(parents=True)
    top = a.output.resolve() / 'rpmbuild'
    for d in ('SPECS', 'SOURCES', 'BUILD', 'BUILDROOT', 'RPMS', 'SRPMS'):
        (top / d).mkdir(parents=True)

    installed = '/opt/saildroid/runtimes/' + a.slot_id
    pkg_name = 'saildroid-slot-' + a.slot_id
    lines = [
        '%global __os_install_post %{nil}',
        '%global debug_package %{nil}',
        '%global _build_id_links none',
        '%global _binary_payload w9.gzdio',
        f'Name: {pkg_name}',
        f'Version: {a.version}',
        f'Release: {a.rpm_release}',
        f'Summary: SailDroid native AOSP API {expected_api} container runtime slot',
        'License: Apache-2.0',
        'BuildArch: aarch64',
        'AutoReqProv: no',
        '',
        '%description',
        f'Version-isolated zero-script Android API {expected_api} container slot for SailDroid.',
        '',
        '%prep',
        '%build',
        '%install',
        f'mkdir -p "%{{buildroot}}{installed}"',
        f"cp -a '{root}/.' \"%{{buildroot}}{installed}/\"",
        '',
        '%files',
        '%defattr(-,root,root,-)',
        '%dir %attr(0755,root,root) /opt/saildroid',
        '%dir %attr(0755,root,root) /opt/saildroid/runtimes',
        f'%dir %attr(0755,root,root) {installed}',
    ]
    for d in inv['directories']:
        lines.append(f'%dir %attr(0755,root,root) {installed}/{d}')
    for rel, info in inv['files'].items():
        lines.append('%%attr(%04o,root,root) %s/%s' % (info['mode'], installed, rel))
    for rel in inv['symlinks']:
        lines.append(f'{installed}/{rel}')

    spec = top / 'SPECS' / (pkg_name + '.spec')
    spec.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    subprocess.run(['rpmbuild', '-bb', '--define', '_topdir ' + str(top), str(spec)], check=True, timeout=600)
    rpms = list((top / 'RPMS').rglob('*.rpm'))
    assert len(rpms) == 1
    rpm = rpms[0]
    reqs = subprocess.check_output(['rpm', '-qp', '--requires', str(rpm)], text=True).splitlines()
    rpm_policy.audit_zero_scripts(root, inv['files'], rpm_requires=reqs)
    print(json.dumps(dict(passed=True, rpm=str(rpm), slot_id=a.slot_id, api=expected_api,
                          sha256=digest(rpm), files=len(inv['files'])), indent=2))


if __name__ == '__main__':
    main()
